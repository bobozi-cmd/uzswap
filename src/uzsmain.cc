#include "uzscommon.h"


/* Config */
static char uzswap_fp[50] = {'u', 'z', 's', 'w', 'a', 'p', '_'};
static int prefix_len = 7;

static uzs_libc *sys = NULL;
static size_t used_mem = 0;
static size_t all_mem = 0;


static void init_uzswap_path(char *uzswap_fp, int prefix_len)
{
    long id = syscall(__NR_getpid);
    /* TID commonly max-nums is 65530*/
    char ctid_r[10];
    int i, j;
    for (i=0; id > 0; id/=10, i++)
    {
        ctid_r[i] =  '0' + id%10;
    }

    for(j=prefix_len; i > 0; i--, j++)
    {
        uzswap_fp[j] = ctid_r[i-1];
    }

    uzswap_fp[j] = '\0';
}


static void memory_summary(size_t all_mem, size_t used_mem)
{
     fprintf(stderr, "\033[0m\033[1;32m[SUMMARY]All memory used in uzsmalloc are %ldKB/%ldKB\033[0m\n", used_mem/1024, all_mem/1024);
}

extern "C"
void __attribute__ ((constructor)) uzs_init(void)
{
    /* Init config */
    init_uzswap_path(uzswap_fp, prefix_len);
    sys = (uzs_libc *)__libc_malloc(sizeof(uzs_libc));
    init_sys(sys, uzswap_fp);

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

    clean_sys(sys);

    /* present result */
    memory_summary(all_mem, used_mem);
}

extern "C"
void *malloc(size_t size)
{   
    all_mem += size;

    if (sys == NULL || sys->enable == SYS_DISABLE)
        return __libc_malloc(size);

    sys->enable = SYS_DISABLE;
    void *ptr;
    // ptr = uzs_malloc(sys, size);
    ptr = __libc_malloc(size);
    // fprintf(stderr, "[-]malloc at %p for %ld content is %c\n", ptr, size, ((char *)ptr)[0]);

    used_mem += size;
    
    sys->enable = SYS_ENABLE;
    return ptr;
}

extern "C"
void free(void* ptr)
{
    if (sys == NULL)
        return __libc_free(ptr);

    // uzs_free(sys, ptr);
    __libc_free(ptr);
}

extern "C" 
void *realloc(void* ptr, size_t size)
{
    if (sys == NULL)
        return __libc_realloc(ptr, size);

    void *newptr;
    // newptr = uzs_realloc(ptr, size);
    newptr = __libc_realloc(ptr, size);
    return newptr;
}