#ifndef _UZSMALLOC_
#define _UZSMALLOC_

#include <stddef.h>
#include <vector>
#include <linux/userfaultfd.h>

#define handle_error(msg) \
    do { perror(msg); exit(EXIT_FAILURE); } while (0)

#define UZSWAP "UZSWAP"

// UDATA_FLAG
#define UDATA_UNUSED 0
#define UDATA_USING  1
#define UDATA_SWAP   2

// ENTRY_FLAG
#define ENTRY_FREE   0
#define ENTRY_USING  1

// metadata
/*
    entry: the metadata to save the mapping relationship 
        between virtual data and uzswap
*/
typedef struct ENTRY{
    void *_va_start;
    long _ua_start;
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
    long _va_size;
    long _ua_size;
    int _state;
} udata;

#define create_udata_default() { \
        ._va_start = NULL, \
        ._va_size = -1, \
        ._ua_size  = -1, \
        ._state = UDATA_UNUSED \
    }

#define create_udata(va_start, va_size, ua_size, state) { \
        ._va_start = va_start, \
        ._va_size = va_size, \
        ._ua_size = ua_size, \
        ._state = state \
    }

/*
    uzswap: the metadata saving the uzswap system infomation
*/
class uzswap
{
private:
    void *_start;        // n page's virtual memory beginning
    size_t _len;          // total size of register virtual memory
    int _page_nums;       // registered pages number
    int _page_size;

    std::vector<udata> _va_pages;
    std::vector<entry> _ua_mappings;

    int _max_using_pages; // maximum pages in using
    int _using_pages;     // the number of using pages


    // compress function
    // void *compress_func;
    // void *decompress_func;

public:
    uzswap();
    ~uzswap();

    // setter
    void set_max_using_pages(int);
    void set_page_size(int);
    void set_udata_state(int, int);
    void set_udata_ua_size(int, long);
    void set_entry(int, void*, long, int);

    void ua_mappings_push_back(entry);

    // getter
    void *start();
    size_t len();
    int page_nums();
    int page_size();

    std::vector<udata> va_pages();
    std::vector<entry> ua_mappings();
    int max_using_pages();
    int using_pages();

    // public methods
    void print_ua_mappings();
    void print_va_pages();
    /*
    void* register_va(void*, int);
        register n virtual page for moniter, 
        return the start virtual address pointer of beginning,
        return MAP_FAILED if function failed;

        if start has been given, meaning that user has 
        applied memories, we only need register without mmap()
        again.
    */
    void* register_va(void*, int);
    void start_userfaultfd();

    // internal methods
    // void write_uzswap(void *);
    // void read_back_page(void *);
    int contains_va(void *);
    void update_using_pages();

    // void* _mmap(size_t);

};

// other
static void
write_uzswap(uzswap *, int);

static void *
read_back_page(uzswap *, int);

static void *
default_handler_thread(void *);

static int
release_pa(void* , size_t);

// warp
typedef struct warp{
    long uffd;
    uzswap *sys;
}warp;

#endif