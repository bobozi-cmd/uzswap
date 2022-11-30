// g++ -w -shared -fPIC uzsmalloc.cc -o libuzsmalloc.so -lz -lpthread
// g++ -w ../test/test_uzsmalloc.cc -o ../test/test_uzsmalloc
// LD_PRELOAD=$PWD/libuzsmalloc.so ../test/test_uzsmalloc
#define _GNU_SOURCE
#include <stddef.h>
#include <stdio.h>
#include <sys/mman.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits.h>


#include "alloc.h"

static uzswap sys;

extern "C"
void __attribute__ ((constructor)) uzs_init(void)
{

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

extern "C"
void *malloc(size_t size)
{
    void *p = NULL;

    if (size == 0 || sys.page_size() == 0 || sys.enable() == DISABLE){
        // constructor not be called
        p = __libc_malloc(size);
    } else {
        int n = size / sys.page_size();

        if (n * sys.page_size() != size){
            p = __libc_malloc(size);
        } else {
            // 只处理申请的内存大小是pagesize的整数倍的情况
            p = sys.uzs_malloc(size);
            // printf("malloc %p\n", p);
        }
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
        // printf("free %p\n", ptr);
    }
}

#endif