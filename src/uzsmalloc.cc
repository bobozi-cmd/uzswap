/**
 * uzsmalloc.cc
*/

#include <unordered_map>

#include <mutex>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <pthread.h>
#include <errno.h>
#include <sys/syscall.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <stdlib.h>
#include <poll.h>
#include <zlib.h>

#include "uzsmain.h"
#include "uzsmalloc.h"

/* ----------- File Global Variables ----------------------------- */
/* Config */
static int uzs_malloc_inited = UZS_FALSE;

/* Runtime */
static long uzs_page_size = 0;
static long uzs_uffd = 0;
static pthread_t uzs_thr;

/**
 * every entry is a memory page
 * va_start   : page start address
 * alloc_size : size user malloced for
 * pa_start   : page start address which is stored in uzswap
 * pa_size    : page compressed size
*/
struct uzs_entry
{
    void *va_start = nullptr;
    size_t alloc_size = 0;
    size_t pa_start = 0;
    size_t pa_size = 0;

};

static std::unordered_map<void*, uzs_entry>* uzs_page_table = nullptr;

/* ----------- Local Functions ----------------------------------- */

static long
register_uffd()
{
    long uffd;      // userfaultfd file descriptor
    struct uffdio_api uffdio_api;

    uffd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
    if (uffd == -1)
        handle_error("userfaultfd");
    uffdio_api.api = UFFD_API;
    uffdio_api.features = 0;
    if (ioctl(uffd, UFFDIO_API, &uffdio_api) == -1)
        handle_error("ioctl-UFFDIO_API");

    return uffd;
}

static void * default_handler_thread(void *arg)
{
    return NULL;
}

static void sig_handler(int sig, siginfo_t *si, void *unused)
{
    
    fprintf(stderr, "Got SIGSEGV at address: %p\n", si->si_addr);

    exit(EXIT_FAILURE);
}

static int
release_pa(void* start, size_t size)
{   
    // return 0 if successfully release,  else failed
    int ret;

#ifdef MADV_REMOVE

    do{
        ret = madvise(start, size, MADV_REMOVE);
    } while (ret == -1 && errno == EAGAIN);

    if (ret == 0){
        return 0;
    }
#endif

#ifdef MADV_DONTNEED

    do{
        ret = madvise(start, size, MADV_DONTNEED);
    } while (ret == -1 && errno == EAGAIN);

    if (ret == 0){
        return 0;
    }
#endif

    return -1;
}

/* ----------- Global Functions ---------------------------------- */
void uzs_malloc_init(const char *uzswap_path)
{
    // 初始化uzswap
    close(open(uzswap_path, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO));
    
    // 初始化参数
    uzs_page_size = sysconf(_SC_PAGE_SIZE);
    uzs_uffd = register_uffd();

    // 开启handler, TODO 传哪些参数，共享内存
    int s = pthread_create(&uzs_thr, NULL, default_handler_thread, (void *)uzs_uffd);
    if (s != 0){
        errno = s;
        handle_error("pthread_create");
    }

    // 注册signel的handler
    struct sigaction sa;

    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = sig_handler;
    if (sigaction(SIGSEGV, &sa, NULL) == -1)
        handle_error("sigaction");

    uzs_malloc_inited = UZS_TRUE;
}

void uzs_malloc_cleanup()
{
    uzs_malloc_inited = UZS_FALSE;
}

void* uzs_malloc(size_t size)
{
    if (uzs_malloc_inited == UZS_FALSE || size == 0)
        return malloc(size);
    
    return malloc(size);
}