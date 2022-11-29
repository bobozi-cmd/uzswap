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
#include <zlib.h>

#include "alloc.h"


uzswap::uzswap()
{
    // init uzswap
    close(open(UZSWAP, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO));

    _page_nums = 0;
    _page_size = sysconf(_SC_PAGE_SIZE);
    _uffd = register_uffd();

    _max_using_pages = 3;
    _using_pages = 0;

    // 开启handler
    int s = pthread_create(&_thr, NULL, default_handler_thread, (void *)this);
    if (s != 0){
        errno = s;
        handle_error("pthread_create");
    }
}

uzswap::~uzswap(){}

void
uzswap::set_max_using_pages(size_t max_using_pages)
{
    if (max_using_pages > 0)
        _max_using_pages = max_using_pages;
}

void
uzswap::set_page_size(size_t page_size)
{
    if (page_size > 0)
        _page_size = page_size;
}

void 
uzswap::set_udata_state(size_t idx, int state)
{
    if (idx >= 0 && idx < _page_nums)
        _va_pages[idx]._state = state;
    update_using_pages();
}

void 
uzswap::set_udata_ua_size(size_t idx, ssize_t ua_size)
{
    if (idx >= 0 && idx < _page_nums)
        _va_pages[idx]._ua_size = ua_size;
}

void
uzswap::set_entry(size_t idx, void* va_start, ssize_t ua_start, int state)
{
    if (idx >= 0 && idx < _ua_mappings.size())
    {
        _ua_mappings[idx]._va_start = va_start;
        _ua_mappings[idx]._ua_start = ua_start;
        _ua_mappings[idx]._state = state;
    }
}

void 
uzswap::ua_mappings_push_back(entry elem)
{
    _ua_mappings.push_back(elem);
}


size_t uzswap::page_nums(){return _page_nums;}
size_t uzswap::page_size(){return _page_size;}
long uzswap::uffd(){return _uffd;}
std::vector<udata> uzswap::va_pages(){return _va_pages;}
std::vector<entry> uzswap::ua_mappings(){return _ua_mappings;}
size_t uzswap::max_using_pages(){return _max_using_pages;}
size_t uzswap::using_pages(){return _using_pages;}

void
uzswap::print_ua_mappings()
{
    printf("UA_MAPPINGS\n");
    printf("No\tva\t\tua\tstate\n");
    for (int i = 0; i < _ua_mappings.size(); i++)
    {
        printf("%d\t%p\t%ld\t%d\n", i, _ua_mappings[i]._va_start, \ 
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
        printf("%d\t%p\t%ld\t%ld\t%d\n", i, _va_pages[i]._va_start, \
            _va_pages[i]._va_size, _va_pages[i]._ua_size, _va_pages[i]._state);
    }    
}

void*
uzswap::uzs_malloc(size_t size)
{
    void *ptr = NULL;
    int n = size / _page_size;

    // 1. 申请内存
    ptr = mmap(NULL, n * _page_size, \
                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED)
        handle_error("uzs malloc -> mmap");

    // 2. 保存udata
    _page_nums += n;
    for (int i = 0; i < n; i++)
    {
        udata tmp = create_udata(ptr + i*_page_size, _page_size, -1, UDATA_UNUSED);
        _va_pages.push_back(tmp);
    }
    update_using_pages();

    // 3. 注册range
    register_range(_uffd, ptr, n * _page_size);

    return ptr;
}

void 
uzswap::uzs_free(void *ptr, size_t target)
{
    udata target_udata = _va_pages[target];
    // 1. 查看udata是否在uzswap中
    if (target_udata._ua_size != -1){
        // 2. 调整uzswap
    }

    // 3. 释放内存
    munmap(ptr, target_udata._va_size);

    // 4. 解除监控uffd

    // TODO 5. 删除udata， 我需要一个zspage对象来存一个整体的udata包含的多个zspage
    // int n = target_udata._va_size / _page_size;
    // printf("n = %d\n", n);
    // for (int i = 0; i < n; i++)
    //     _va_pages.erase(_va_pages.begin() + target);

}

ssize_t 
uzswap::contains_va(void *target_va)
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


// other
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

static void
register_range(long uffd, void *start, size_t len)
{
    struct uffdio_register uffdio_register;

    if (start == NULL)
        handle_error("You must use register_va() first!");

    uffdio_register.range.start = (unsigned long)start;
    uffdio_register.range.len = len;
    uffdio_register.mode = UFFDIO_REGISTER_MODE_MISSING;   

    if (ioctl(uffd, UFFDIO_REGISTER, &uffdio_register) == -1)
        handle_error("ioctl-UFFDIO_REGISTER");
}

static void *
default_handler_thread(void *arg)
{

}

static int
release_pa(void* start, size_t size)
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