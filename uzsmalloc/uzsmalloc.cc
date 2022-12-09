#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>

#include "alloc.h"

static uzswap sys;

extern "C"
void __attribute__ ((constructor)) uzs_init(void)
{
    /* Do not enable preload for child processes */
    unsetenv("DYLD_INSERT_LIBRARIES");
    unsetenv("LD_PRELOAD");
}

#if defined(__linux__)
/*
    Thanks for d99kris/heapusage:
        https://github.com/d99kris/heapusage
*/
/* ----------- Linux Wrapper Functions --------------------------- */
/* Extern declarations of glibc actual heap functions */
extern "C" void *__libc_malloc(size_t size);
extern "C" void __libc_free(void* ptr);
extern "C" void *__libc_realloc(void* ptr, size_t size);

extern "C"
void *malloc(size_t size)
{
    void *p = NULL;
    if (size < 4096 || sys.page_size() == 0 || sys.enable() == DISABLE) {
        p = __libc_malloc(size);
        // fprintf(stderr, "[Test] small malloc size = %d + page_size %ld enable=%d\n", size, sys.page_size(), sys.enable());
    } else {
        sys.set_enable(DISABLE);
        p = sys.uzs_malloc(size);
        // p = __libc_malloc(size);
        sys.set_enable(ENABLE);
        fprintf(stderr, "[Test] %p malloc size = %d\n", p, size);
    }
    // fprintf(stderr, "[Test] malloc size = %d\n", size);

    return p;
}

extern "C"
void free(void* ptr)
{
    ssize_t target = sys.contains_va(ptr);
 
    if (target == -1){
        __libc_free(ptr);
    } else {
        sys.uzs_free(ptr);
        fprintf(stderr, "[Test] free %p\n", ptr);
    }

}

extern "C"
void *realloc(void *ptr, size_t size)
{
    // If ptr is a null pointer, 
    // realloc() shall be equivalent to malloc() for the specified size.
    
    void* newp = __libc_realloc(ptr, size);
    return newp;
}

#endif
