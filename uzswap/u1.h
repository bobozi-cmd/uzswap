#ifndef _U1_H_
#define _U1_H_

#include <stddef.h>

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
    void* va_start;     // virtual memory beginning address 
    size_t va_size;    // virtual memory size

    long ua_start;     // UZSWAP beginning address
    size_t ua_size;    // UZSWAP size

    int state;         // udata's state
public:
    udata();
    ~udata();
    
    void set_va(void* va_start, size_t va_size);
    void set_ua(long ua_start, size_t ua_size);
    void set_state(int state);
    
    void* get_va_start();
    long get_ua_start();
    size_t get_va_size();
    size_t get_ua_size();
    int get_state();
};


void* 
_malloc(size_t nelem, size_t elsize, void (*compression_func)(struct udata *));

void
write_uzswap(struct udata *udata);


#endif


