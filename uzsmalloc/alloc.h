#ifndef _UZSMALLOC_
#define _UZSMALLOC_

#include <stddef.h>
#include <vector>
#include <pthread.h>
#include <stdlib.h>
#include <signal.h>
#include <linux/types.h>

// #define handle_error(msg) \
//     do { perror(msg); exit(EXIT_FAILURE); } while (0)
#define handle_error(msg) \
    do { fprintf(stderr, msg); fprintf(stderr, "\n"); exit(EXIT_FAILURE); } while (0)


#ifndef UFFD_USER_MODE_ONLY
    #define UFFD_USER_MODE_ONLY 1
#endif

#define UZSWAP "UZSWAP"

// UDATA_FLAG
#define UDATA_UNUSED 0
#define UDATA_USING  1
#define UDATA_SWAP   2

// UDATA_END
#define IS_END  0
#define NOT_END 1

// ENTRY_FLAG
#define ENTRY_FREE   0
#define ENTRY_USING  1

// UZSWAP_ENABLE
#define ENABLE  0
#define DISABLE 1

// metadata
/*
    entry: the metadata to save the mapping relationship 
        between virtual data and uzswap
*/
typedef struct ENTRY{
    void *_va_start;
    ssize_t _ua_start;
    int _state;
} entry;

#define create_entry_default() { \
        ._va_start = NULL, \
        ._ua_start = -1, \
        ._state = ENTRY_FREE \
    }

#define create_entry(va_start, ua_start, state) { \
        ._va_start = va_start, \
        ._ua_start = ua_start, \
        ._state = state \
    }

/*
    udata: the metadata saving the virtual page infomation
*/
typedef struct UDATA{
    void *_va_start;
    ssize_t _ua_size;
    int _state;
    int _is_end;
} udata;

#define create_udata_default() { \
        ._va_start = NULL, \
        ._ua_size  = -1, \
        ._state = UDATA_UNUSED, \
        ._is_end = IS_END \
    }

#define create_udata(va_start, ua_size, state, is_end) { \
        ._va_start = va_start, \
        ._ua_size = ua_size, \
        ._state = state, \
        ._is_end = is_end \
    }


/*
    uzswap: the metadata saving the uzswap system infomation
*/
class uzswap
{
private:
    // size_t _page_nums;       // pages number
    size_t _page_size;
    long _uffd;
    pthread_t _thr;           // ID of thread that handles page faults
    int _enable;

    std::vector<udata> _va_pages;
    std::vector<entry> _ua_mappings;

    size_t _max_using_pages; // maximum pages in using
    size_t _using_pages;     // the number of using pages

public:
    uzswap();
    ~uzswap();

    // setter
    void set_max_using_pages(size_t max_using_pages);
    void set_page_size(size_t page_size);
    void set_udata_state(size_t idx, int state);
    void set_udata_ua_size(size_t idx, ssize_t ua_size);
    
    void set_entry_state(size_t idx, int state);
    void set_entry(size_t idx, void* va_start, ssize_t ua_start, int state);
    ssize_t find_entry_by_va(void* va);

    void set_enable(int flag);

    void ua_mappings_push_back(entry elem);

    // getter
    size_t page_nums();
    size_t page_size();
    long uffd();
    int enable();

    std::vector<udata> va_pages();
    std::vector<entry> ua_mappings();
    size_t max_using_pages();
    size_t using_pages();

    // others functions
    void print_ua_mappings();
    void print_va_pages();

    void* uzs_malloc(size_t size);
    void uzs_free(void *ptr);

    ssize_t contains_va(void *target_va);
    void update_using_pages();

};

// other
static long
register_uffd();

static void
register_range(long uffd, void *start, size_t len);

static void 
start_uffd();

static void
write_uzswap(uzswap *sys, size_t target_idx);

static void *
read_back_page(uzswap *sys, size_t target_idx);

static void *
default_handler_thread(void *arg);

static int
release_pa(void* start, size_t size);

static void
handler(int sig, siginfo_t *si, void *unused);

#endif