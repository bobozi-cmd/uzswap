#ifndef _U4_3_1_
#define _U4_3_1_

#include <stddef.h>
#include <vector>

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
    size_t _ua_start;
    int _state;
} entry;

#define create_entry_default() { \
        ._va_start = NULL, \
        ._ua_start = -1, \
        ._state = ENTRY_FREE \
    };

#define create_entry(va_start, ua_start, state) { \
        ._va_start = va_start, \
        ._ua_start = ua_start, \
        ._state = state \
    };

/*
    udata: the metadata saving the virtual page infomation
*/
typedef struct UDATA{
    void *_va_start;
    size_t _va_size;
    size_t _ua_size;
    int _state;
} udata;

#define create_udata_default() { \
        ._va_start = NULL, \
        ._va_size = -1, \
        ._ua_size  = -1, \
        ._state = UDATA_UNUSED \
    };

#define create_udata(va_start, va_size, ua_size, state) { \
        ._va_start = va_start, \
        ._va_size = va_size, \
        ._ua_size = ua_size, \
        ._state = state \
    };

/*
    uzswap: the metadata saving the uzswap system infomation
*/
class uzswap
{
private:
    void *_start;        // n page's virtual memory beginning
    size_t _len;          // total size of register virtual memory
    int _page_nums;       // registered pages number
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

    // getter
    void *start();
    size_t len();
    int page_nums();
    std::vector<udata> va_pages();
    std::vector<entry> ua_mappings();
    int max_using_pages();
    int using_pages();

    // methods
    void print_ua_mappings();
    void print_va_pages();

    void* register_va(void*, int);
    void* _mmap(size_t);


};

// other
int
release_pa(void* , size_t);

#endif