#ifndef _UZSMALLOC_H_
#define _UZSMALLOC_H_

#define SYS_ENABLE  0
#define SYS_DISABLE 1

typedef struct PREF {
    size_t compress_times = 0;
    double count_ratio = 0.0;  // 百分制%

} uzs_pref;

typedef struct UZSLIBC{

    uzs_pagetable *pt;
    uzs_file_pagetable *fpt;
    long uffd;
    char *uzswap_fp;
    pthread_t thr;
    long page_size;
    int enable;
    uzs_pref pref;

} uzs_libc;

void init_sys(uzs_libc *sys, char *path);
void clean_sys(uzs_libc *sys);

void *uzs_malloc(uzs_libc *sys, size_t size);
void uzs_free(uzs_libc *sys, void* ptr);
void *uzs_realloc(uzs_libc *sys, void* ptr, size_t size);

// userfaultfd
static long register_uffd();
static void register_range(long uffd, void *start, size_t len);
static void unregister_range(long uffd, void *start, size_t len);
static void *uffd_handler_thread(void *arg);

// segmentfault
static void register_segfault();
static void segmentfault_handler_thread(int sig, siginfo_t *si, void *unused);
static int resume_with_mprotect_rw(void* addr, size_t length);


// tools
static inline void *get_page_start(void *addr);
static inline int release_pa(void* start, size_t size);
static inline void select_page2swap(uzs_libc *sys, void *target_va);
static inline void select_fileloc2write(uzs_libc *sys, uzs_entry *tentry, uzs_page *tpage, size_t file_len, int fd);
static inline void write_uzswap(uzs_libc *sys,  uzs_entry *tentry, uzs_page *tpage);
static inline void *read_back_uzswap(uzs_libc *sys, uzs_entry *tentry, uzs_page *tpage);

static inline size_t uzs_round_up(size_t num_to_round, size_t multiple);
int contains_va(void *vstart, size_t len, void *target);

#endif