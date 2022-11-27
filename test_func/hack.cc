// #define _GNU_SOURCE
#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <string.h>

// static void *(*real_malloc)(size_t) = NULL;
// static void (*real_free)(void *) = NULL;

// static void mtrace_init(void)
// {
//     real_malloc = (void *(*)(size_t))dlsym(RTLD_NEXT, "malloc");
//     real_free = (void (*)(void *))dlsym(RTLD_NEXT,"free");
// }

// void *malloc(size_t len)
// {

//     printf("malloc call %zu\n", len); //printf call malloc internally

//     return NULL;
// }

// void free(void *ptr){ 
//     void * caller = (void *)(long)__builtin_return_address(0);
//     printf("free call %p from %p\n", ptr, caller);
//     (*real_free)(ptr);
// }

static void* (*real_malloc)(size_t);

void *malloc(size_t size)
{
    void *p = NULL;
    fprintf(stderr, "malloc(%ld) = ", size);
    p = real_malloc(size);
    fprintf(stderr, "%p\n", p);
    return p;
}

static void __mtrace_init(void) __attribute__((constructor));
static void __mtrace_init(void)
{
    void *handle = NULL;
    handle = dlopen("libc.so.6", RTLD_LAZY);
    if (NULL == handle) {
        return;
    }
    real_malloc = (void *(*)(size_t))dlsym(handle, "malloc");
    if (NULL == real_malloc) {
        return;
    }
}


int strcmp(const char *s1, const char *s2) {
    printf("s1: %s, s2: %s\n", s1, s2);
	return 0;
}