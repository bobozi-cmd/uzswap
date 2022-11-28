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

// static void* (*real_malloc)(size_t);
// static void (*real_free)(void *);
static uzswap sys;

// static void __mtrace_init(void) __attribute__((constructor));

// static void __mtrace_init(void)
// {
//     void *handle = RTLD_NEXT;

//     real_malloc = (void *(*)(size_t))dlsym(handle, "malloc");
//     real_free = (void (*)(void *))dlsym(handle, "free");

//     if (NULL == real_malloc || NULL == real_free) {
//         return;
//     }
// }

// void *malloc(size_t size)
// {
//     void *p = NULL;
//     p = real_malloc(size);

//     fprintf(stderr, "[HOOK] you call my malloc(%ld) = %p\n", size, p);
//     return p;
// }

// void free(void *ptr)
// {

//     (*real_free)(ptr);

//     fprintf(stdout, "[HOOK] you call my free\n");
// }


#if defined(__linux__)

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

// extern "C"
// void *calloc(size_t nmemb, size_t size)
// {
//   if (hu_bypass) return __libc_calloc(nmemb, size);

//   hu_recursion_checker recursion_checker;
//   if (recursion_checker.is_recursive_call()) return __libc_calloc(nmemb, size);

//   void *ptr = hu_enable_humalloc ? hu_calloc(nmemb, size) : __libc_calloc(nmemb, size);;
//   log_event(EVENT_MALLOC, ptr, nmemb * size);

//   return ptr;
// }

// extern "C"
// void *realloc(void *ptr, size_t size)
// { 
//   if (hu_bypass) return __libc_realloc(ptr, size);

//   hu_recursion_checker recursion_checker;
//   if (recursion_checker.is_recursive_call()) return __libc_realloc(ptr, size);

//   void *newptr = hu_enable_humalloc ? hu_realloc(ptr, size) : __libc_realloc(ptr, size);
//   if (ptr != nullptr)
//   {
//     log_event(EVENT_FREE, ptr, 0);
//   }

//   if (size != 0)
//   {
//     log_event(EVENT_MALLOC, newptr, size);
//   }

//   return newptr;
// }
#endif