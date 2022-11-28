// g++ -w -shared -fPIC uzsmalloc.cc -o uzsmalloc.so -ldl
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>

static void* (*real_malloc)(size_t);
static void (*real_free)(void *);

// static void __mtrace_init(void) __attribute__((constructor));

// static void __mtrace_init(void)
// {
//     void *handle = RTLD_NEXT;

//     real_malloc = (void *(*)(size_t))dlsym(handle, "malloc");
//     real_free = (void (*)(void *))dlsym(handle,"free");
//     if (NULL == real_malloc || NULL == real_free) {
//         return;
//     }
// }

static void mtrace_init(void)
{
    void *handle = RTLD_NEXT;

    real_malloc = (void *(*)(size_t))dlsym(handle, "malloc");
    real_free = (void (*)(void *))dlsym(handle, "free");
    if (NULL == real_malloc || NULL == real_free) {
        return;
    }
}

void *malloc(size_t size)
{
    
    if(real_malloc == NULL) {
        mtrace_init();
    }

    void *p = NULL;

    // 1. real_malloc
    fprintf(stderr, "malloc(%ld) = ", size);
    p = real_malloc(size);
    fprintf(stderr, "%p\n", p);
    // 2. my_malloc

    // 3. log malloced regions

    fprintf(stderr, "[HOOK] you call my malloc\n");
    
    return p;
}

void free(void *ptr)
{
    if(real_free == NULL) {
        mtrace_init();
    }

    (*real_free)(ptr);

    fprintf(stdout, "[HOOK] you call my free\n");
}