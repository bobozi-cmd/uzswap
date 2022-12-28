/**
 * uzsmain.cc
*/
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>

#include <bits/stdc++.h>

#include <zlib.h>
#include <pthread.h>

#include "uzsmain.h"
#include "uzsmalloc.h"

/* Config */
static char uzswap_file[50] = {'u', 'z', 's', 'w', 'a', 'p', '_'};


/* State */
static int uzs_enable_malloc = UZS_FALSE;
static size_t uzs_memory = 0;

/* Recursion detection */
static int uzs_callcount = 0;
#ifdef __linux__
    static pthread_mutex_t uzs_recursive_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
# else
    #warning "unsupported platform"
#endif

#if defined(__GLIBC__)
extern "C" void __libc_freeres();
namespace __gnu_cxx
{
  void __freeres();
}
#endif

/* ----------- Local Functions ----------------------------------- */
class uzs_recursion_checker
{
public:
    uzs_recursion_checker()
    {
        pthread_mutex_lock(&uzs_recursive_lock);
        ++uzs_callcount;
    }

    ~uzs_recursion_checker()
    {
        --uzs_callcount;
        pthread_mutex_unlock(&uzs_recursive_lock);
    }

    bool is_recursive_call()
    {
        return (uzs_callcount > 1);
    }
};


static inline void memory_summary()
{
    fprintf(stderr, "\033[0m\033[1;32m[SUMMARY]All memory used in uzsmalloc are %ldKB\033[0m\n", uzs_memory/1024);
}

static void init_uzswap_path()
{
    long id = syscall(__NR_getpid);

    /* TID commonly max-nums is 65530*/
    char ctid_r[10];
    int i, j;
    for (i=0; id > 0; id/=10, i++)
    {
        ctid_r[i] =  '0' + id%10;
    }
    
    for(j=7; i > 0; i--, j++)
    {
        uzswap_file[j] = ctid_r[i-1];
    }
    uzswap_file[j] = '\0';
}

/* ----------- Global Functions ---------------------------------- */
extern "C"
void __attribute__ ((constructor)) uzs_init(void)
{
    /* Init config */
    init_uzswap_path();
    uzs_enable_malloc = UZS_TRUE;
    if (uzs_enable_malloc == UZS_TRUE)
    {
        uzs_malloc_init(uzswap_file);
    }

    /* Do not enable preload for child processes */
    unsetenv("DYLD_INSERT_LIBRARIES");
    unsetenv("LD_PRELOAD");

}

extern "C"
void __attribute__ ((destructor)) uzs_fini(void)
{
#if defined(__GLIBC__)
    /* Free libc resources */
    __libc_freeres();
    __gnu_cxx::__freeres();
#endif

    if (uzs_enable_malloc == UZS_TRUE)
    {
        uzs_enable_malloc = UZS_FALSE;
        uzs_malloc_cleanup();
    }

    /* present result */
    memory_summary();
}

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
    uzs_recursion_checker recursion_checker;
    if (recursion_checker.is_recursive_call())
        return __libc_malloc(size);

    if (uzs_enable_malloc == UZS_FALSE)
        return __libc_malloc(size);

    void *ptr;
    ptr = uzs_malloc(size);
    // fprintf(stderr, "[-]malloc at %p for %ld content is %c\n", ptr, size, ((char *)ptr)[0]);

    uzs_memory += size;

    return ptr;
}

extern "C"
void free(void* ptr)
{
    uzs_recursion_checker recursion_checker;
    if (recursion_checker.is_recursive_call())
        return __libc_free(ptr);
    
    if (uzs_enable_malloc == UZS_FALSE)
        return __libc_free(ptr);

    uzs_free(ptr);
    // __libc_free(ptr);
}

extern "C" 
void *realloc(void* ptr, size_t size)
{
    uzs_recursion_checker recursion_checker;
    if (recursion_checker.is_recursive_call())
        return __libc_realloc(ptr, size);
    
    if (uzs_enable_malloc == UZS_FALSE)
        return __libc_realloc(ptr, size);

    void *newptr;
    newptr = uzs_realloc(ptr, size);
    return newptr;
}

#else
    #warning "Unsupported platform"
#endif