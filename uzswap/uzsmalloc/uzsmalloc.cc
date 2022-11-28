// g++ -w -shared -fPIC uzsmalloc.cc -o libuzsmalloc.so -lz -lpthread
// g++ -w ../test/test_uzsmalloc.cc -o ../test/test_uzsmalloc
// LD_PRELOAD=$PWD/uzsmalloc.so ../test/test_uzsmalloc
#define _GNU_SOURCE
#include <stddef.h>
#include <stdio.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits.h>
// #include <pthread.h>

#include "alloc.h"

static uzswap sys;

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
    p = __libc_malloc(size);

    fprintf(stderr, "[HOOK] you call my malloc(%ld) = %p\n", size, p);
    return p;
}

extern "C"
void free(void* ptr)
{
    __libc_free(ptr);  

    fprintf(stdout, "[HOOK] you call my free\n");
}

#endif