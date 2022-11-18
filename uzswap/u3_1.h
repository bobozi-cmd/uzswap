#ifndef _U3_1_H_
#define _U3_1_H_

#include <stddef.h>
#include <vector>

#define handle_error(msg) \
    do { perror(msg); exit(EXIT_FAILURE); } while (0)

#define UZSWAP "UZSWAP"
#define UZSWAP_SIZE 10*1024*1024

// udata state
// UDATA_NEW: udata has been created
// UDATA_USE: udata is using
// UDATA_SWAP: udata has been swapped to UZSWAP
#define UDATA_NEW  0
#define UDATA_USE  1
#define UDATA_SWAP 2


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


void* 
_mmap(size_t size, void (*compression_func)(struct udata *));

void
write_uzswap(struct udata udata);

udata
select_udata();

int
release_memory(void* start, size_t size);

void
read_page_back_uzswap(void* page_ptr, void (*decompression_func)(struct udata *));

void
delete_uzswap(ssize_t offset, ssize_t size);

void
print_udata_list();

int
check_use_list();

#endif

