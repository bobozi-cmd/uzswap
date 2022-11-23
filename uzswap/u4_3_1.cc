#include <stdio.h>
#include <vector>
#include <fcntl.h>
#include <stdlib.h>
#include <inttypes.h>
#include <unistd.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <poll.h>

#include "u4_3_1.h"

#ifndef DEBUG
    #define DEBUG
#endif

uzswap::uzswap()
{
    // init uzswap
    close(open(UZSWAP, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO));

    _start = NULL;
    _len = -1;
    _page_nums = -1;
    _page_size = sysconf(_SC_PAGE_SIZE);

    _max_using_pages = 3;
    _using_pages = -1;

}

uzswap::~uzswap(){}

void
uzswap::set_max_using_pages(int max_using_pages)
{
    if (max_using_pages > 0)
        _max_using_pages = max_using_pages;
}

void
uzswap::set_page_size(int page_size)
{
    if (page_size > 0)
        _page_size = page_size;
}

void 
uzswap::set_udata_state(int idx, int state)
{
    if (idx >= 0 && idx < _page_nums)
        _va_pages[idx]._state = state;
    update_using_pages();
}

void *uzswap::start(){return _start;}
size_t uzswap::len(){return _len;}
int uzswap::page_nums(){return _page_nums;}
int uzswap::page_size(){return _page_size;}
std::vector<udata> uzswap::va_pages(){return _va_pages;}
std::vector<entry> uzswap::ua_mappings(){return _ua_mappings;}
int uzswap::max_using_pages(){return _max_using_pages;}
int uzswap::using_pages(){return _using_pages;}

void
uzswap::print_ua_mappings()
{
    printf("UA_MAPPINGS");
    printf("No\tva\t\tua\tstate\n");
    for (int i = 0; i < _ua_mappings.size(); i++)
    {
        printf("%d\t%p\t%zu\t%d\n", i, _ua_mappings[i]._va_start, \ 
            _ua_mappings[i]._ua_start, _ua_mappings[i]._state);
    }
}

void
uzswap::print_va_pages()
{
    printf("VA_PAGES\n");
    printf("No\tva\t\tva_size\tua_size\tstate\n");
    for(int i = 0; i < _va_pages.size(); i++)
    {
        printf("%d\t%p\t%zu\t%zu\t%d\n", i, _va_pages[i]._va_start, \
            _va_pages[i]._va_size, _va_pages[i]._ua_size, _va_pages[i]._state);
    }    
}

void*
uzswap::register_va(void* start, int n)
{
    _start = start;
    // TODO: 检测用户指定的区域是否可以全部访问
    if (_start == NULL)
        _start = mmap(NULL, n*_page_size, \
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    
    if (_start == MAP_FAILED)
        handle_error("register va");

    _page_nums = n;
    _len = n * _page_size;

    // TODO: 如果是用户指定的start，还要确定里面是否已经有page被使用了
    _using_pages = 0;

    // 注册_va_pages
    for (int i = 0; i < _page_nums; i++)
    {
        udata tmp = create_udata(_start + i*_page_size, \
            _page_size, -1, UDATA_UNUSED);
        _va_pages.push_back(tmp);
    }

#ifdef DEBUG
    printf("[Stub] you registered %d pages beginning at %p\n", _page_nums,  _start);
#endif

    return _start;
}

void
uzswap::start_userfaultfd()
{
    long uffd;      // userfaultfd file descriptor
    struct uffdio_api uffdio_api;
    struct uffdio_register uffdio_register;

    pthread_t thr;      /* ID of thread that handles page faults */

    // 1. 创建并开启userfaultfd对象
    uffd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);
    if (uffd == -1)
        handle_error("userfaultfd");
    uffdio_api.api = UFFD_API;
    uffdio_api.features = 0;
    if (ioctl(uffd, UFFDIO_API, &uffdio_api) == -1)
        handle_error("ioctl-UFFDIO_API");
    
    // 2. 注册userfaultfd的监控范围
    if (_start == NULL)
        handle_error("You must use register_va() first!");
    
    uffdio_register.range.start = (unsigned long) _start;
    uffdio_register.range.len = _len;
    uffdio_register.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(uffd, UFFDIO_REGISTER, &uffdio_register) == -1)
        handle_error("ioctl-UFFDIO_REGISTER");

    // 3. 创建线程来处理#PF
    warp args = {
        .uffd = uffd,
        .sys = this
    };
    int s = pthread_create(&thr, NULL, default_handler_thread, (void *)&args);
    if (s != 0){
        errno = s;
        handle_error("pthread_create");
    }

#ifdef DEBUG
    printf("[Stub] you successfully start the monitor of userfaultfd\n");
#endif

}

// TODO: need a params for compress
void
uzswap::write_uzswap(void * target_va)
{
    if (_using_pages < _max_using_pages)
        return;
    
    // write other page to uzswap
    int target_idx = contains_va(target_va);
    if (target_idx == -1)
        handle_error("write uzswap->target va not contained");
    
    udata target_udata = _va_pages[target_idx];

}

void
uzswap::read_back_page(void * target_va)
{}

int
uzswap::contains_va(void * target_va)
{
    for(int i = 0; i < _va_pages.size(); i++)
    {
        udata target_udata = _va_pages[i];
        if (target_udata._va_start <= target_va && target_udata._va_start + target_udata._va_size > target_va)
            return i;
    }

    return -1;   // target_va isn't contained in va_pages
}

void 
uzswap::update_using_pages()
{
    int tmp = 0;
    for (int i=0; i < _page_nums; i++)
    {
        if (_va_pages[i]._state == UDATA_USING)
            tmp++;
    }
    _using_pages = tmp;
}

void *
default_handler_thread(void *arg)
{
    static struct uffd_msg msg;
    static int fault_cnt = 0;
    long uffd;
    uzswap *sys;
    static void *page = NULL;
    struct uffdio_copy uffdio_copy;
    ssize_t nread;
    unsigned long long target_va;
    int target_idx;

    uffd = ((warp *)arg)->uffd;
    sys  = ((warp *)arg)->sys;

    for (;;) {

        struct pollfd pollfd;
        int nready;
        pollfd.fd = uffd;
        pollfd.events = POLLIN;
        nready = poll(&pollfd, 1, -1);
        if (nready == -1)
            handle_error("poll");
        
        printf("\nfault_handler_thread():\n");
        printf("    poll() returns: nready = %d; "
                "POLLIN = %d; POLLERR = %d\n", nready,
                (pollfd.revents & POLLIN) != 0,
                (pollfd.revents & POLLERR) != 0);

        /* Read an event from the userfaultfd. */

        nread = read(uffd, &msg, sizeof(msg));
        if (nread == 0) {
            printf("EOF on userfaultfd!\n");
            exit(EXIT_FAILURE);
        }

        if (nread == -1)
            handle_error("read");

        /* We expect only one kind of event; verify that assumption. */

        if (msg.event != UFFD_EVENT_PAGEFAULT) {
            fprintf(stderr, "Unexpected event on userfaultfd\n");
            exit(EXIT_FAILURE);
        }
        target_va = msg.arg.pagefault.address;
        // target_page = (void *) ((unsigned long)target_va & ~(sys->page_size() - 1));
        target_idx = sys->contains_va((void *)target_va);

        /* Display info about the page-fault event. */
        printf("    UFFD_EVENT_PAGEFAULT event: ");
        printf("flags = %"PRIx64"; ", msg.arg.pagefault.flags);
        printf("address = %p\n", target_va);

        // ------------------------------------
        /*
        UFFDIO_WAKE
            (Since Linux 4.3.)  Wake up the thread waiting for page-fault
            resolution on a specified memory address range.
        */

        if (sys->using_pages() < sys->max_using_pages())
        {
            if (page == NULL) {
                page = mmap(NULL, sys->page_size(), PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (page == MAP_FAILED)
                    handle_error("mmap");
            }

            memset(page, 'A' + fault_cnt % 20, sys->page_size());
            fault_cnt++;

            uffdio_copy.src = (unsigned long) page;
            uffdio_copy.dst = (unsigned long) sys->va_pages()[target_idx]._va_start;
            uffdio_copy.len = sys->page_size();
            uffdio_copy.mode = 0;
            uffdio_copy.copy = 0;

            sys->set_udata_state(target_idx, UDATA_USING);
            
        } 
        else {
            printf("TODO\n");
        }

        printf("        (uffdio_copy.copy returned %"PRId64")\n", uffdio_copy.copy);

#ifdef DEBUG
        printf("%d--------%d---------%d\n", sys->using_pages(), sys->max_using_pages(), target_idx);
#endif

        if (ioctl(uffd, UFFDIO_COPY, &uffdio_copy) == -1)
            handle_error("ioctl-UFFDIO_COPY");
    }

}

static int
release_memory(void* start, size_t size)
{   // return 0 if successfully release,  else failed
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
