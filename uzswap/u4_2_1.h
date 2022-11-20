#ifndef _U3_2_H_
#define _U3_2_H_

#include <stddef.h>
#include <vector>

#define handle_error(msg) \
    do { perror(msg); exit(EXIT_FAILURE); } while (0)

#define UZSWAP "UZSWAP"
#define UZSWAP_SIZE 10*1024*1024

// uzswap_entry state
// UDATA_NEW: block has been freed
// UDATA_USE: block is using
#define UE_FREE  0
#define UE_USE  1


// metedata
class udata
{
private:
    void* va_start;    // virtual memory beginning address 
    size_t va_size;    // virtual memory size
                       // UZSWAP beginning address calculate by ua_size;
    size_t ua_size;    // UZSWAP size
public:
    udata();
    ~udata();
    
    void set_va(void* va_start, size_t va_size);
    void set_ua(size_t ua_size);
    
    void* get_va_start();
    size_t get_va_size();
    size_t get_ua_size();
};

struct uzswap_entry
{
    void* va_start;
    size_t ua_start;
    char state;
};


class uzswap
{
private:
    int page_size;
    int max_page_elem;
    std::vector<uzswap_entry> mapping;
    std::vector<udata> uzswap_list, use_list;
    void* uzswap_cache;

public:

    uzswap();
    ~uzswap();

    void set_page_size(int page_size);
    int get_page_size();
    
    std::vector<udata> get_uzswap_list();
    std::vector<udata> get_use_list();

    // mapping's methods
    void write_uzswap(int target);
    void read_back_uzswap(void* page_ptr, void (*decompression_func)(udata *));
    int mapping_size();
    void print_mapping();
    
    // uzswap_list + use_list methods
    void print_lists();
    int use_list_size();
    int uzswap_list_size();
    int select_udata();

    // _mmap_page 一次只申请一个page
    // _mmap 可以一次申请整数倍个page，va不一定连续，（好像监控必须要连续的va？）
    void* _mmap_page(size_t size, size_t (*compression_func)(udata *));
    void* _mmap(size_t size, size_t (*compression_func)(udata *));
};


int
release_memory(void* start, size_t size);

#endif

