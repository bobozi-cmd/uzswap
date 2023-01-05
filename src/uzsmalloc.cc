#include "uzscommon.h"

void init_sys(uzs_libc *sys, char *path)
{
    sys->pt = (uzs_pagetable *)__libc_malloc(sizeof(uzs_pagetable));
    init_pagetable(sys->pt);
    sys->fpt = (uzs_file_pagetable *)__libc_malloc(sizeof(uzs_file_pagetable));
    init_file_pagetable(sys->fpt);

    sys->uffd = register_uffd();
    sys->uzswap_fp = path;
    sys->page_size = sysconf(_SC_PAGE_SIZE);

    // 打开uzswap文件
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO);
    if(fd == -1)
        handle_error("init_sys: fd == -1");
    close(fd);

    // 开启uffd_handler
    int s = pthread_create(&sys->thr, NULL, uffd_handler_thread, (void *)sys);
    if (s != 0){
        errno = s;
        handle_error("init_sys: s != 0");
    }

    // 注册segmentfault的handler
    register_segfault();

    sys->enable = SYS_ENABLE;
}

void clean_sys(uzs_libc *sys)
{
    sys->enable = SYS_DISABLE;
}

void *uzs_malloc(uzs_libc *sys, size_t size)
{
}

// userfaultfd
static long register_uffd()
{
    long uffd;      // userfaultfd file descriptor
    struct uffdio_api uffdio_api;

    uffd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK );
    if (uffd == -1)
        handle_error("userfaultfd");
    uffdio_api.api = UFFD_API;
    uffdio_api.features = 0;
    if (ioctl(uffd, UFFDIO_API, &uffdio_api) == -1)
        handle_error("ioctl-UFFDIO_API");

    return uffd;
}

static void register_range(long uffd, void *start, size_t len)
{
    struct uffdio_register uffdio_register;

    uffdio_register.range.start = (unsigned long)start;
    uffdio_register.range.len = len;
    uffdio_register.mode = UFFDIO_REGISTER_MODE_MISSING;   

    if (ioctl(uffd, UFFDIO_REGISTER, &uffdio_register) == -1){

        fprintf(stderr, "error : %s\n", strerror(errno));
        handle_error("ioctl-UFFDIO_REGISTER");
    }
}

static void unregister_range(long uffd, void *start, size_t len)
{
    uffdio_range uffdio_range;

    uffdio_range.start = (unsigned long) start;
    uffdio_range.len = len;
    if (ioctl(uffd, UFFDIO_UNREGISTER, &uffdio_range) == -1)
        handle_error("ioctl-UFFDIO_UNREGISTER");    
}

static void * uffd_handler_thread(void *arg)
{
    
}

// segmentfault
static void register_segfault()
{
    struct sigaction sa;

    sa.sa_flags = SA_RESTART;
    sa.sa_handler = NULL;
    sa.sa_sigaction = segmentfault_handler_thread;
    sa.sa_flags |= SA_SIGINFO;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGSEGV, &sa, NULL) == -1)
        handle_error("sigaction");
}

static void segmentfault_handler_thread(int sig, siginfo_t *si, void *unused)
{
    fprintf(stderr, "Got SIGSEGV at address: %p, code: %d errno: %d\n", si->si_addr, si->si_code, si->si_errno);
    resume_with_mprotect_rw(si->si_addr, sysconf(_SC_PAGE_SIZE));
}

static int resume_with_mprotect_rw(void* addr, size_t length)
{
    addr = get_page_start(addr);

    int ret = mprotect(addr, length, PROT_READ|PROT_WRITE);
    if (ret != 0)
    {
        fprintf(stderr, "mprotect failed to set RW with %d. errno: %d\n", ret, errno);
        handle_error("resume_with_mprotect_rw");
    }

    return ret;
}

// tools
static inline void *get_page_start(void *addr)
{
    long page_size = sysconf(_SC_PAGE_SIZE);
    return (void*)((unsigned long)addr & ~(page_size-1));
}

static int release_pa(void* start, size_t size)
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


static inline size_t uzs_round_up(size_t num_to_round, size_t multiple)
{
    if (multiple == 0) return num_to_round;

    int remainder = num_to_round % multiple;
    if (remainder == 0) return num_to_round;

    return (num_to_round + multiple - remainder);
}