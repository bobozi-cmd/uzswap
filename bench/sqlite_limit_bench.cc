// uzswap_sqlite_limit: N-22 Direction A Extreme Performance Exploration on SQLite
// Supports:
//   --init-db <path> --db-mb 512 --page-size 16384  (builds realistic structured DB once)
//   --db <path> --backend kernel|uffd --workload w1_scan|w2_range|w3_oltp|w4_zipf [options]

#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <vector>

#include "data_pattern.h"
#include "latency_histogram.h"
#include "uffd_sqlite_pcache.h"
#include "uffd_utils.h"
#include "zipf.h"

namespace {

using uzswap::bench::LatencyHistogram;
using uzswap::bench::ZipfGenerator;
using uzswap::sqlite_limit::EngineConfig;
using uzswap::sqlite_limit::EngineStats;
using uzswap::sqlite_limit::SqlitePcacheBridge;
using uzswap::uffd::now_ns;

struct Args {
  bool init_db = false;
  std::string db_path = "/tmp/uzswap_n22.db";
  std::string backend = "kernel";     // kernel | uffd
  std::string mode = "cross_thread";  // cross_thread | sigbus
  std::string compressor = "lz4";     // lz4 | zstd
  std::string workload = "w1_scan";   // w1_scan | w2_range | w3_oltp | w4_zipf
  std::size_t db_mb = 512;
  std::size_t page_size = 16384;      // 16384 | 32768
  std::size_t budget_mb = 240;        // uffd internal RAM budget (inside 256 MiB cgroup)
  std::size_t ops = 0;                // 0 = workload default
  bool async_evict = true;
  bool clean_skip = true;
  bool pin_handler = false;
  uint64_t seed = 43;
};

Args parse_args(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string k = argv[i];
    auto val = [&](const char* f) -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(std::string("Missing value for ") + f);
      return argv[++i];
    };
    if (k == "--init-db") a.init_db = true;
    else if (k == "--db") a.db_path = val("--db");
    else if (k == "--backend") a.backend = val("--backend");
    else if (k == "--mode") a.mode = val("--mode");
    else if (k == "--compressor") a.compressor = val("--compressor");
    else if (k == "--workload") a.workload = val("--workload");
    else if (k == "--db-mb") a.db_mb = std::stoull(val("--db-mb"));
    else if (k == "--page-size") a.page_size = std::stoull(val("--page-size"));
    else if (k == "--budget-mb") a.budget_mb = std::stoull(val("--budget-mb"));
    else if (k == "--ops") a.ops = std::stoull(val("--ops"));
    else if (k == "--async-evict") a.async_evict = (std::stoull(val("--async-evict")) != 0);
    else if (k == "--clean-skip") a.clean_skip = (std::stoull(val("--clean-skip")) != 0);
    else if (k == "--pin-handler") a.pin_handler = (std::stoull(val("--pin-handler")) != 0);
    else if (k == "--seed") a.seed = std::stoull(val("--seed"));
    else if (k == "-h" || k == "--help") {
      std::cerr << "Usage: " << argv[0] << " [--init-db] --db <path> --backend kernel|uffd --workload w1_scan|w2_range|w3_oltp|w4_zipf\n";
      std::exit(0);
    } else {
      throw std::invalid_argument("Unknown flag: " + k);
    }
  }
  return a;
}

void exec_sql(sqlite3* db, const char* sql) {
  char* err = nullptr;
  int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
  if (rc != SQLITE_OK) {
    std::string msg = err ? err : sqlite3_errmsg(db);
    sqlite3_free(err);
    throw std::runtime_error(std::string("SQL error: ") + msg + " | SQL: " + sql);
  }
}

std::string make_payload(uint64_t id, uint64_t seed) {
  // Realistic semi-structured JSON-like payload (~1024 bytes): ~4x LZ4 compressible
  // with unique per-row random suffix (zero cross-row accidental duplication).
  uint64_t s = uzswap::bench::derive_seed(seed, id, 17ULL);
  auto next_hex = [&]() -> char {
    s = uzswap::bench::splitmix64(s);
    static constexpr char kHex[] = "0123456789abcdef";
    return kHex[s & 0xf];
  };
  std::string p;
  p.reserve(1024);
  p += "{\"entity\":\"order_record\",\"region\":\"ap-east-1\",\"status\":\"settled\","
       "\"currency\":\"USD\",\"tier\":\"enterprise\",\"flags\":\"00001100\",\"id\":";
  p += std::to_string(id);
  p += ",\"summary\":\"standard_order_ledger_entry_with_audit_metadata_v2\","
       "\"items\":[{\"sku\":\"SKU-0001\",\"qty\":1,\"price\":1999},"
       "{\"sku\":\"SKU-0002\",\"qty\":2,\"price\":4999}],"
       "\"padding\":\"";
  p.append(520, 'A' + static_cast<char>(id % 4));
  p += "\",\"nonce\":\"";
  for (int i = 0; i < 160; ++i) p.push_back(next_hex());
  p += "\"}";
  return p;
}

int init_database(const Args& args) {
  std::remove(args.db_path.c_str());
  sqlite3* db = nullptr;
  if (sqlite3_open(args.db_path.c_str(), &db) != SQLITE_OK) {
    throw std::runtime_error("sqlite3_open failed");
  }
  std::string ps_sql = "PRAGMA page_size = " + std::to_string(args.page_size) + ";";
  exec_sql(db, ps_sql.c_str());
  exec_sql(db, "PRAGMA journal_mode = OFF;");
  exec_sql(db, "PRAGMA synchronous = OFF;");
  exec_sql(db, "CREATE TABLE records (id INTEGER PRIMARY KEY, grp INTEGER NOT NULL, val INTEGER NOT NULL, payload TEXT NOT NULL);");
  exec_sql(db, "BEGIN TRANSACTION;");

  // ~1.05 KB per row => ~950 rows/MiB => ~486,400 rows for 512 MiB
  const uint64_t num_rows = static_cast<uint64_t>(args.db_mb) * 920ULL;
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db, "INSERT INTO records(id, grp, val, payload) VALUES(?, ?, ?, ?);", -1,
                         &stmt, nullptr) != SQLITE_OK) {
    throw std::runtime_error("prepare INSERT failed");
  }

  for (uint64_t id = 1; id <= num_rows; ++id) {
    std::string payload = make_payload(id, args.seed);
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(id));
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(id % 4096));
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>((id * 31) % 100000));
    sqlite3_bind_text(stmt, 4, payload.c_str(), static_cast<int>(payload.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
      throw std::runtime_error("INSERT step failed");
    }
    sqlite3_reset(stmt);
  }
  sqlite3_finalize(stmt);
  exec_sql(db, "CREATE INDEX idx_grp ON records(grp);");
  exec_sql(db, "COMMIT;");
  exec_sql(db, "PRAGMA journal_mode = DELETE;");

  // Report actual page count & size
  sqlite3_stmt* ps = nullptr;
  sqlite3_prepare_v2(db, "PRAGMA page_count;", -1, &ps, nullptr);
  int64_t pc = 0;
  if (sqlite3_step(ps) == SQLITE_ROW) pc = sqlite3_column_int64(ps, 0);
  sqlite3_finalize(ps);
  sqlite3_close(db);

  std::cout << "{\"init_db\": \"" << args.db_path << "\", \"rows\": " << num_rows
            << ", \"page_size\": " << args.page_size << ", \"page_count\": " << pc
            << ", \"db_mb\": " << std::fixed << std::setprecision(2)
            << (static_cast<double>(pc * args.page_size) / (1024.0 * 1024.0)) << "}\n";
  return 0;
}

double timeval_to_ms(const timeval& tv) noexcept {
  return static_cast<double>(tv.tv_sec) * 1000.0 + static_cast<double>(tv.tv_usec) / 1000.0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args args = parse_args(argc, argv);
    if (args.init_db) return init_database(args);

    if (args.backend == "uffd") {
      EngineConfig cfg;
      cfg.mode = args.mode;
      cfg.compressor = args.compressor;
      cfg.page_size = args.page_size;
      cfg.max_slots = (args.db_mb * 1024ULL * 1024ULL / args.page_size) + 4096;
      cfg.budget_bytes = args.budget_mb * 1024ULL * 1024ULL;
      cfg.async_evict = args.async_evict;
      cfg.clean_skip = args.clean_skip;
      cfg.pin_handler = args.pin_handler;
      SqlitePcacheBridge::install(cfg);
    }

    sqlite3* db = nullptr;
    if (sqlite3_open(args.db_path.c_str(), &db) != SQLITE_OK) {
      throw std::runtime_error(std::string("sqlite3_open failed: ") + sqlite3_errmsg(db));
    }

    // Large SQLite cache_size so entire DB fits in user-space Page Cache
    // (managed either by kernel zswap via cgroup memory.max or by our uffd pcache).
    // PRAGMA mmap_size=0 disables OS mmap bypass.
    exec_sql(db, "PRAGMA mmap_size = 0;");
    exec_sql(db, "PRAGMA cache_size = -1048576;");  // 1 GiB logical cache
    exec_sql(db, "PRAGMA synchronous = OFF;");
    exec_sql(db, "PRAGMA journal_mode = MEMORY;");
    exec_sql(db, "PRAGMA temp_store = MEMORY;");

    // Query row count
    int64_t num_rows = 0;
    {
      sqlite3_stmt* st = nullptr;
      sqlite3_prepare_v2(db, "SELECT MAX(id) FROM records;", -1, &st, nullptr);
      if (sqlite3_step(st) == SQLITE_ROW) num_rows = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
    if (num_rows <= 0) throw std::runtime_error("Empty database");

    // Warmup: full table scan to populate entire Page Cache into RAM / compressed pool!
    int64_t warmup_sum = 0;
    {
      sqlite3_stmt* st = nullptr;
      sqlite3_prepare_v2(db, "SELECT SUM(val) FROM records;", -1, &st, nullptr);
      if (sqlite3_step(st) == SQLITE_ROW) warmup_sum = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
    // Drop OS file page cache of the DB file so it doesn't compete inside cgroup memory.max
    {
      int dfd = ::open(args.db_path.c_str(), O_RDONLY);
      if (dfd >= 0) {
        ::posix_fadvise(dfd, 0, 0, POSIX_FADV_DONTNEED);
        ::close(dfd);
      }
    }

    if (args.backend == "uffd" && SqlitePcacheBridge::last_pool) {
      SqlitePcacheBridge::last_pool->set_measuring(true);
    }

    LatencyHistogram hist;
    uint64_t completed_ops = 0;
    int64_t query_sink = 0;

    rusage ru_b{}, ru_a{};
    getrusage(RUSAGE_SELF, &ru_b);
    const uint64_t t0 = now_ns();

    if (args.workload == "w1_scan") {
      // W1: Full/large-range sequential aggregation scans (64-row chunks -> 4 full passes)
      const std::size_t n_ops = args.ops > 0 ? args.ops : 2048;
      const int64_t span = std::max<int64_t>(1, num_rows / 512);  // ~1 MiB per query
      sqlite3_stmt* st = nullptr;
      sqlite3_prepare_v2(db, "SELECT SUM(val), COUNT(*) FROM records WHERE id BETWEEN ? AND ?;", -1,
                         &st, nullptr);
      for (std::size_t i = 0; i < n_ops; ++i) {
        const int64_t lo = static_cast<int64_t>((i % 512) * span) + 1;
        const int64_t hi = lo + span - 1;
        const uint64_t q0 = now_ns();
        sqlite3_bind_int64(st, 1, lo);
        sqlite3_bind_int64(st, 2, hi);
        if (sqlite3_step(st) == SQLITE_ROW) query_sink += sqlite3_column_int64(st, 0);
        sqlite3_reset(st);
        hist.record_ns(now_ns() - q0);
        ++completed_ops;
      }
      sqlite3_finalize(st);
    } else if (args.workload == "w2_range") {
      // W2: Random B-Tree range queries (each scanning ~64-128 rows = ~4-8 16KB leaf pages)
      const std::size_t n_ops = args.ops > 0 ? args.ops : 4096;
      std::mt19937_64 rng(uzswap::bench::derive_seed(args.seed, 2, 11));
      std::uniform_int_distribution<int64_t> dist(1, std::max<int64_t>(1, num_rows - 128));
      sqlite3_stmt* st = nullptr;
      sqlite3_prepare_v2(db, "SELECT SUM(val), LENGTH(payload) FROM records WHERE id BETWEEN ? AND ?;", -1,
                         &st, nullptr);
      for (std::size_t i = 0; i < n_ops; ++i) {
        const int64_t lo = dist(rng);
        const int64_t hi = lo + 95;  // ~96 rows ~ 6 16KB leaf pages
        const uint64_t q0 = now_ns();
        sqlite3_bind_int64(st, 1, lo);
        sqlite3_bind_int64(st, 2, hi);
        if (sqlite3_step(st) == SQLITE_ROW) query_sink += sqlite3_column_int64(st, 0);
        sqlite3_reset(st);
        hist.record_ns(now_ns() - q0);
        ++completed_ops;
      }
      sqlite3_finalize(st);
    } else if (args.workload == "w3_oltp") {
      // W3: Mixed OLTP (80% small range read + 20% UPDATE, rolled back every 128 ops
      // to keep in-memory rollback journal tiny and leave the DB file clean across runs)
      const std::size_t n_ops = args.ops > 0 ? args.ops : 4096;
      std::mt19937_64 rng(uzswap::bench::derive_seed(args.seed, 3, 13));
      std::uniform_int_distribution<int64_t> dist(1, std::max<int64_t>(1, num_rows - 32));
      std::uniform_real_distribution<double> prob(0.0, 1.0);
      sqlite3_stmt* sel = nullptr;
      sqlite3_stmt* upd = nullptr;
      sqlite3_prepare_v2(db, "SELECT SUM(val) FROM records WHERE id BETWEEN ? AND ?;", -1, &sel, nullptr);
      sqlite3_prepare_v2(db, "UPDATE records SET val = val + 1 WHERE id = ?;", -1, &upd, nullptr);

      bool in_txn = false;
      for (std::size_t i = 0; i < n_ops; ++i) {
        if (!in_txn) {
          exec_sql(db, "BEGIN TRANSACTION;");
          in_txn = true;
        }
        const int64_t id = dist(rng);
        const bool is_write = (prob(rng) < 0.20);
        const uint64_t q0 = now_ns();
        if (is_write) {
          sqlite3_bind_int64(upd, 1, id);
          if (sqlite3_step(upd) != SQLITE_DONE) {
            throw std::runtime_error(std::string("UPDATE failed: ") + sqlite3_errmsg(db));
          }
          sqlite3_reset(upd);
        } else {
          sqlite3_bind_int64(sel, 1, id);
          sqlite3_bind_int64(sel, 2, id + 31);  // ~2 16KB pages
          if (sqlite3_step(sel) == SQLITE_ROW) query_sink += sqlite3_column_int64(sel, 0);
          sqlite3_reset(sel);
        }
        hist.record_ns(now_ns() - q0);
        ++completed_ops;
        if ((i + 1) % 128 == 0) {
          exec_sql(db, "ROLLBACK;");
          in_txn = false;
        }
      }
      if (in_txn) exec_sql(db, "ROLLBACK;");
      sqlite3_finalize(sel);
      sqlite3_finalize(upd);
    } else if (args.workload == "w4_zipf") {
      // W4: Pure random Zipf(alpha=0.99) point lookups
      const std::size_t n_ops = args.ops > 0 ? args.ops : 32768;
      const uint64_t perm_seed = uzswap::bench::derive_seed(args.seed, 0, 4);
      ZipfGenerator zipf(static_cast<std::size_t>(num_rows), 0.99,
                         uzswap::bench::derive_seed(args.seed, 1, 3), perm_seed);
      sqlite3_stmt* st = nullptr;
      sqlite3_prepare_v2(db, "SELECT val, LENGTH(payload) FROM records WHERE id = ?;", -1, &st, nullptr);
      for (std::size_t i = 0; i < n_ops; ++i) {
        const int64_t id = static_cast<int64_t>(zipf.next()) + 1;
        const uint64_t q0 = now_ns();
        sqlite3_bind_int64(st, 1, id);
        if (sqlite3_step(st) == SQLITE_ROW) query_sink += sqlite3_column_int64(st, 0);
        sqlite3_reset(st);
        hist.record_ns(now_ns() - q0);
        ++completed_ops;
      }
      sqlite3_finalize(st);
    } else {
      throw std::invalid_argument("Unknown workload: " + args.workload);
    }

    const uint64_t t1 = now_ns();
    getrusage(RUSAGE_SELF, &ru_a);

    EngineStats st{};
    if (args.backend == "uffd" && SqlitePcacheBridge::last_pool) {
      SqlitePcacheBridge::last_pool->set_measuring(false);
      st = SqlitePcacheBridge::last_pool->stats();
    }

    // End-to-end integrity check!
    bool integrity_ok = false;
    {
      sqlite3_stmt* ic = nullptr;
      sqlite3_prepare_v2(db, "PRAGMA quick_check;", -1, &ic, nullptr);
      if (sqlite3_step(ic) == SQLITE_ROW) {
        const unsigned char* txt = sqlite3_column_text(ic, 0);
        integrity_ok = (txt != nullptr && std::strcmp(reinterpret_cast<const char*>(txt), "ok") == 0);
      }
      sqlite3_finalize(ic);
    }
    sqlite3_close(db);

    const double elapsed_ms = static_cast<double>(t1 - t0) / 1e6;
    const double qps = elapsed_ms > 0.0 ? (static_cast<double>(completed_ops) / (elapsed_ms / 1000.0)) : 0.0;
    const double user_ms = timeval_to_ms(ru_a.ru_utime) - timeval_to_ms(ru_b.ru_utime);
    const double sys_ms = timeval_to_ms(ru_a.ru_stime) - timeval_to_ms(ru_b.ru_stime);
    const long majflt = ru_a.ru_majflt - ru_b.ru_majflt;
    const long nvcsw = ru_a.ru_nvcsw - ru_b.ru_nvcsw;
    const long nivcsw = ru_a.ru_nivcsw - ru_b.ru_nivcsw;
    const uint64_t total_ev = st.clean_evicts_skipped + st.dirty_evicts_compressed;
    const double clean_skip_ratio =
        total_ev > 0 ? (static_cast<double>(st.clean_evicts_skipped) / static_cast<double>(total_ev)) : 0.0;
    const double pool_ratio =
        st.final_pool_bytes > 0
            ? (static_cast<double>(st.final_raw_compressed_bytes) / static_cast<double>(st.final_pool_bytes))
            : 0.0;

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "{\n"
              << "  \"exp\": \"n22_sqlite\",\n"
              << "  \"backend\": \"" << args.backend << "\",\n"
              << "  \"mode\": \"" << (args.backend == "uffd" ? args.mode : "kernel") << "\",\n"
              << "  \"compressor\": \"" << args.compressor << "\",\n"
              << "  \"workload\": \"" << args.workload << "\",\n"
              << "  \"page_size\": " << args.page_size << ",\n"
              << "  \"budget_mb\": " << args.budget_mb << ",\n"
              << "  \"async_evict\": " << (args.async_evict ? "true" : "false") << ",\n"
              << "  \"clean_skip\": " << (args.clean_skip ? "true" : "false") << ",\n"
              << "  \"ops\": " << completed_ops << ",\n"
              << "  \"elapsed_ms\": " << elapsed_ms << ",\n"
              << "  \"qps\": " << qps << ",\n"
              << "  \"latency_us\": {\"p50\": " << hist.percentile_us(0.50)
              << ", \"p90\": " << hist.percentile_us(0.90)
              << ", \"p99\": " << hist.percentile_us(0.99)
              << ", \"mean\": " << hist.mean_us() << "},\n"
              << "  \"user_ms\": " << user_ms << ",\n"
              << "  \"sys_ms\": " << sys_ms << ",\n"
              << "  \"majflt\": " << majflt << ",\n"
              << "  \"nvcsw\": " << nvcsw << ",\n"
              << "  \"nivcsw\": " << nivcsw << ",\n"
              << "  \"faults_in\": " << st.faults_in << ",\n"
              << "  \"clean_evicts_skipped\": " << st.clean_evicts_skipped << ",\n"
              << "  \"dirty_evicts_compressed\": " << st.dirty_evicts_compressed << ",\n"
              << "  \"clean_skip_ratio\": " << clean_skip_ratio << ",\n"
              << "  \"sync_evict_fallbacks\": " << st.sync_evict_fallbacks << ",\n"
              << "  \"madvise_calls\": " << st.madvise_calls << ",\n"
              << "  \"pagemap_scans\": " << st.pagemap_scans << ",\n"
              << "  \"final_resident_mb\": " << (static_cast<double>(st.final_resident_bytes) / (1024.0 * 1024.0)) << ",\n"
              << "  \"final_pool_mb\": " << (static_cast<double>(st.final_pool_bytes) / (1024.0 * 1024.0)) << ",\n"
              << "  \"pool_ratio\": " << pool_ratio << ",\n"
              << "  \"handler_errors\": " << st.handler_errors << ",\n"
              << "  \"integrity_ok\": " << (integrity_ok ? "true" : "false") << ",\n"
              << "  \"warmup_sum\": " << warmup_sum << ",\n"
              << "  \"query_sink\": " << query_sink << "\n"
              << "}\n";
    return (integrity_ok && st.handler_errors == 0) ? 0 : 1;
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << "\n";
    return 1;
  }
}
