#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include <signal.h>

#include "alloc.h"

static uzswap sys;
static size_t all_uzs_mem = 0;


extern "C"
void __attribute__ ((constructor)) uzs_init(void)
{
    /* Do not enable preload for child processes */
    unsetenv("DYLD_INSERT_LIBRARIES");
    unsetenv("LD_PRELOAD");
}

extern "C"
void __attribute__ ((destructor)) uzs_fini(void)
{
    fprintf(stderr, "[SUM] all uzs memory is %ldB\n", all_uzs_mem);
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
extern "C" void *__libc_calloc(size_t nmemb, size_t size);
extern "C" void *__libc_realloc(void* ptr, size_t size);

extern "C"
void *malloc(size_t size)
{
    void *p = NULL;
    if (size < 4096 || sys.page_size() == 0 || sys.enable() == DISABLE) {
        p = __libc_malloc(size);
    } else {
        sys.set_enable(DISABLE);
        p = sys.uzs_malloc(size);
        sys.set_enable(ENABLE);
        fprintf(stderr, "[Test] %p malloc size = %d\n", p, size);
        all_uzs_mem += size;
    }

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

    // fprintf(stderr, "[SUM] all uzs memory is %ldB\n", all_uzs_mem);

}


extern "C"
void *calloc(size_t nmemb, size_t size)
{

    void *p = NULL;
    if (size * nmemb < 4096 || sys.page_size() == 0 || sys.enable() == DISABLE) {
        p = __libc_calloc(nmemb, size);
    } else {
        p = __libc_calloc(nmemb, size);
        fprintf(stderr, "[Test] calloc %p for %ldB\n", p, size*nmemb);
    }

    return p;
}

extern "C"
void *realloc(void *ptr, size_t size)
{
    // If ptr is a null pointer, 
    // realloc() shall be equivalent to malloc() for the specified size.
    
    ssize_t target = sys.contains_va(ptr);
    void* newp;

    if (sys.enable() == DISABLE || target == -1){
        newp = __libc_realloc(ptr, size);
    } else {
        newp = __libc_realloc(ptr, size);
        fprintf(stderr, "[Test] realloc %p for %ldB\n", ptr, size);
    }

    return newp;
}

#endif
