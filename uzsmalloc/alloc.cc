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

#define DEBUG

uzswap::uzswap()
{
    // init uzswap
    close(open(UZSWAP, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO));

    // _page_nums = 0;
    _page_size = sysconf(_SC_PAGE_SIZE);
    _uffd = register_uffd();
    _enable = ENABLE;

    _max_using_pages = 10;
    _using_pages = 0;

    // 开启handler
    int s = pthread_create(&_thr, NULL, default_handler_thread, (void *)this);
    if (s != 0){
        errno = s;
        handle_error("pthread_create");
    }

    // 注册signel的handler
    struct sigaction sa;

    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = handler;
    if (sigaction(SIGSEGV, &sa, NULL) == -1)
        handle_error("sigaction");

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
    if (idx >= 0 && idx < _va_pages.size())
        _va_pages[idx]._state = state;
    update_using_pages();
}

void 
uzswap::set_udata_ua_size(size_t idx, ssize_t ua_size)
{
    if (idx >= 0 && idx < _va_pages.size())
        _va_pages[idx]._ua_size = ua_size;
}

void 
uzswap::set_entry_state(size_t idx, int state)
{
    if (idx >= 0 && idx < _ua_mappings.size())
        _ua_mappings[idx]._state = state;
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

ssize_t
uzswap::find_entry_by_va(void *va)
{
    for(int i = 0; i < _ua_mappings.size(); i++)
    {
        entry tmp = _ua_mappings[i];
        if (tmp._va_start <= va && tmp._va_start + _page_size > va){
            return i;
        }
    }

#ifdef DEBUG
    fprintf(stderr, "[Stub] not found va entry %p\n", va);
    
    fprintf(stderr, "=====================find_entry================\n");
    // print_va_pages();
    // print_ua_mappings();
#endif

    return -1;
}

void
uzswap::set_enable(int flag)
{
    if (flag != ENABLE && flag != DISABLE)
        handle_error("set_enable->unexpected flag");
    _enable = flag;
}

void 
uzswap::ua_mappings_push_back(entry elem)
{
    _ua_mappings.push_back(elem);
}


size_t uzswap::page_nums(){return _va_pages.size();}
size_t uzswap::page_size(){return _page_size;}
long uzswap::uffd(){return _uffd;}
int uzswap::enable(){return _enable;}
std::vector<udata> uzswap::va_pages(){return _va_pages;}
std::vector<entry> uzswap::ua_mappings(){return _ua_mappings;}
size_t uzswap::max_using_pages(){return _max_using_pages;}
size_t uzswap::using_pages(){return _using_pages;}

void
uzswap::print_ua_mappings()
{
    fprintf(stderr, "UA_MAPPINGS\n");
    fprintf(stderr, "No\tva\t\t\tua\tstate\n");
    for (int i = 0; i < _ua_mappings.size(); i++)
    {
        fprintf(stderr, "%d\t%p\t%ld\t%d\n", i, _ua_mappings[i]._va_start, \ 
            _ua_mappings[i]._ua_start, _ua_mappings[i]._state);
    }
}

void
uzswap::print_va_pages()
{
    fprintf(stderr, "VA_PAGES\n");
    fprintf(stderr, "No\tva\t\t\tua_size\tstate\tis_end\n");
    for(int i = 0; i < _va_pages.size(); i++)
    {
        fprintf(stderr, "%d\t%p\t%ld\t%d\t%d\n", i, _va_pages[i]._va_start, \
                _va_pages[i]._ua_size, _va_pages[i]._state, _va_pages[i]._is_end);
    }    
}

void*
uzswap::uzs_malloc(size_t size)
{
    void *ptr = NULL;
    int n = size / _page_size;

    if (n * _page_size < size)
        n += 1;

    // 1. 申请内存
    ptr = mmap(NULL, n * _page_size, \
                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED)
        handle_error("uzs malloc -> mmap");

    // 2. 保存udata
    // _page_nums += n;

    udata tmp;
    int i;
    for (i = 0; i < n-1; i++)
    {
        tmp = create_udata(ptr + i*_page_size, -1, UDATA_UNUSED, NOT_END);
        _va_pages.push_back(tmp);
    }
    tmp = create_udata(ptr + i*_page_size, -1, UDATA_UNUSED, IS_END);
    _va_pages.push_back(tmp);

    // 3. 注册range
    // register_range(_uffd, ptr, n * _page_size);
    
    // 4. 更新参数using_pages
    update_using_pages();

    // while (_using_pages >= _max_using_pages){
    //     // 需要先写入一个page，空出位置
    //     // 选择第一个USING状态的page进行写入
    //     size_t write_idx;
    //     for (write_idx = 0; write_idx < _page_nums; write_idx++){
    //         if (_va_pages[write_idx]._state == UDATA_USING)
    //             break;
    //     }
    //     write_uzswap(this, write_idx);
    // }

#ifdef DEBUG
    fprintf(stderr, "[Stub] uzs malloc for %ld memory\n", size);
#endif

    return ptr;
}

void 
uzswap::uzs_free(void *ptr)
{
    size_t target = contains_va(ptr);
    udata target_udata = _va_pages[target];
    size_t target_memsize = _page_size;
    ssize_t entry_idx;
    uffdio_range uffdio_range;

#ifdef DEBUG
    fprintf(stderr, "==============================3===========================\n");
    print_va_pages();
    print_ua_mappings();
#endif

    // 查看udata是否在uzswap中
    if (target_udata._state == UDATA_SWAP){
        // 调整uzswap, 直接修改元数据就行
        entry_idx = find_entry_by_va(target_udata._va_start);
        set_entry(entry_idx, NULL, -1, ENTRY_FREE);
    }
    
    // 如果udata是连续的，还需要继续清除剩下的pages
    while (target_udata._is_end != IS_END)
    {
        // 删除udata元数据
        _va_pages.erase(_va_pages.begin() + target);
        
        target_udata = _va_pages[target];
        target_memsize += _page_size;

        if (target_udata._state == UDATA_SWAP){
            entry_idx = find_entry_by_va(target_udata._va_start);
            set_entry(entry_idx, NULL, -1, ENTRY_FREE);
        }
    }

    if (target_udata._is_end == IS_END)
        _va_pages.erase(_va_pages.begin() + target);

    // 解除监控uffd (解除监控必须在munmap操作之前，不然会报错（There was no mapping in the specified address range.)
    uffdio_range.start = (unsigned long) ptr;
    uffdio_range.len = target_memsize;
    if (ioctl(_uffd, UFFDIO_UNREGISTER, &uffdio_range) == -1)
        handle_error("ioctl-UFFDIO_UNREGISTER");

    // 释放内存
    munmap(ptr, target_memsize);

    // 更新参数using_pages
    update_using_pages();

#ifdef DEBUG
    fprintf(stderr, "==============================4===========================\n");
    print_va_pages();
    print_ua_mappings();
#endif

#ifdef DEBUG
    fprintf(stderr, "[Stub] uzs_free ptr=%p, size=%ld\n", ptr, target_memsize);
#endif
}

ssize_t 
uzswap::contains_va(void *target_va)
{
    for(int i = 0; i < _va_pages.size(); i++)
    {
        udata target_udata = _va_pages[i];
        if (target_udata._va_start <= target_va && target_udata._va_start + _page_size > target_va)
            return i;
    }

    return -1;   // target_va isn't contained in va_pages    
}

void 
uzswap::update_using_pages()
{
    int tmp = 0;
    for (int i=0; i < _va_pages.size(); i++)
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

static void
write_uzswap(uzswap *sys, size_t target_idx)
{
    // 压缩数据
    size_t compress_size = sys->page_size();
    unsigned char compress_buf[sys->page_size()];
    // 出bug，会在compress这里卡住，我猜测是因为已经触发了PF，当compress再次触发PF，会被阻塞掉。。。
    // 每次handler被启动时会关闭uzs_malloc功能，等handler结束再开启，目前运行没有问题 2022.12.01
    compress(compress_buf, &compress_size, (unsigned char *)(sys->va_pages()[target_idx]._va_start), sys->page_size());
    
    sys->set_udata_ua_size(target_idx, compress_size);
    udata udata = sys->va_pages()[target_idx];
    
    //write info
    void *ptr = compress_buf;
    size_t n = udata._ua_size, size = 1;
    FILE *uzswap_fd;

    struct stat uzswap_stat;
    size_t s;
    long offset = -1;
    size_t file_size;
    int i;

    // 1.打开UZSWAP，并且检查文件状态
    uzswap_fd = fopen(UZSWAP, "r+");  //  在 UNIX/Linux 平台中，用文本方式或二进制方式打开文件没有任何区别。
    if (uzswap_fd == NULL)
        handle_error("write_uzswap->fopen");

    fseek(uzswap_fd, 0, SEEK_END);
    file_size = ftell(uzswap_fd);
    if (file_size == -1)
        handle_error("write_uzswap->ftell");

    // 2.在mapping里面找到可以使用的block 或者 使用新开辟的空间
    for(i = 0; i < sys->ua_mappings().size(); i++){
        if (sys->ua_mappings()[i]._state == ENTRY_FREE){
            offset = i * sys->page_size();
            break;
        }
    }

    if (offset < 0){
        // 需要开辟新的空间了
        offset = file_size;
        entry new_region = create_entry(udata._va_start, offset, ENTRY_USING);
        sys->ua_mappings_push_back(new_region);
    }else{
        // 直接修改已存在的entry
        sys->set_entry(target_idx, udata._va_start, offset, ENTRY_USING);
    }

    // 调整元数据
    sys->set_udata_state(target_idx, UDATA_SWAP);

    // 定位文件写入位置
    if (fseek(uzswap_fd, offset, SEEK_SET) != 0)
        handle_error("write_uzswap->fseek");

    // 3. 写入内容，不够page_size的整数倍则补齐
    s = fwrite(ptr, size, n, uzswap_fd);
    if (size*n < sys->page_size()){
        char buf[sys->page_size() - size*n] = {' '};
        s += fwrite(buf, 1, sys->page_size() - size*n, uzswap_fd);
    }

    if (s != sys->page_size()){
        if (s == -1)
            handle_error("write_uzswap->write");

        fprintf(stderr, "write_uzswap->partial write\n");
        exit(EXIT_FAILURE);
    }
    fclose(uzswap_fd);       

    // 4. 释放内存
#ifdef DEBUG   
    fprintf(stderr, "[Stub] Release Memory in %p compress to size %ld\n", sys->va_pages()[target_idx]._va_start, compress_size);
#endif

    if (release_pa(sys->va_pages()[target_idx]._va_start, sys->page_size()) != 0)
        handle_error("write_uzswap->release_memory");
    
    // 更新状态
    sys->update_using_pages();
}

static void *
read_back_page(uzswap *sys, size_t target_idx)
{
    udata target_udata = sys->va_pages()[target_idx];
    entry target_entry;
    ssize_t target_entry_idx;
    void *ptr;
    long offset = -1;

    // 1. 找到该page在uzswap中的位置
#ifdef DEBUG_1
    fprintf(stderr, "===================1===================\n");
    sys->print_va_pages();
    sys->print_ua_mappings();
#endif

    target_entry_idx = sys->find_entry_by_va(target_udata._va_start);
    if (target_entry_idx == -1)
        handle_error("read_back_page->find_entry_by_va");
    
    target_entry = sys->ua_mappings()[target_entry_idx];
    offset = target_entry._ua_start;

    if (offset < 0)
        handle_error("read page back uzswap -> entry");

    // 2. 打开文件，并把数据映射到内存中, mmap是以page size为单位的
    int fd = open(UZSWAP, O_RDWR);
    ptr = mmap(NULL, sys->page_size(), PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, offset);
    if (ptr == MAP_FAILED)
        handle_error("read back mmap");

    // 3. 解压缩
    size_t uncompress_size;
    void *uncompress_ptr = malloc(sys->page_size());
    uncompress((unsigned char *)uncompress_ptr, &uncompress_size, (unsigned char *)ptr, target_udata._ua_size);

    // 4. 关闭文件
    close(fd);
    munmap(ptr, sys->page_size());

    // 5. 调整元数据
    sys->set_udata_ua_size(target_idx, -1);
    sys->set_udata_state(target_idx, UDATA_USING);
    sys->set_entry(target_entry_idx, NULL, -1, ENTRY_FREE);
    sys->update_using_pages();

#ifdef DEBUG
    fprintf(stderr, "[Stub] read page back %p\n", target_udata._va_start);
#endif

#ifdef DEBUG_1
    fprintf(stderr, "===================2===================\n");
    sys->print_va_pages();
    sys->print_ua_mappings();
#endif


    return uncompress_ptr;
}

static void *
default_handler_thread(void *arg)
{
    static struct uffd_msg msg;
    uzswap *sys;
    static void *page = NULL;
    struct uffdio_copy uffdio_copy;
    ssize_t nread;
    unsigned long long target_va;
    int target_idx;

    sys  = (uzswap *)arg;

    for (;;) {

        struct pollfd pollfd;
        int nready;
        pollfd.fd = sys->uffd();
        pollfd.events = POLLIN;
        
        nready = poll(&pollfd, 1, -1);
        if (nready == -1)
            handle_error("poll");

        sys->set_enable(DISABLE);

        /* Read an event from the userfaultfd. */

        nread = read(sys->uffd(), &msg, sizeof(msg));
        if (nread == 0) {
            fprintf(stderr, "EOF on userfaultfd!\n");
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
        target_idx = sys->contains_va((void *)target_va);

#ifdef DEBUG
        fprintf(stderr, "[Stub] PF at address = %p\n", target_va);
#endif

        // ------------------------------------
        // UDATA_USING won't trigger a #PF
        // two conditions: UDATA_SWAP or UDATA_UNUSED and < or >=

        sys->update_using_pages();
        while (sys->using_pages() >= sys->max_using_pages()){
            // 需要先写入一个page，空出位置
            // 选择第一个USING状态的page进行写入

            size_t write_idx;
            for (write_idx = 0; write_idx < sys->page_nums(); write_idx++){
                if (write_idx != target_idx && sys->va_pages()[write_idx]._state == UDATA_USING)
                    break;
            }
            write_uzswap(sys, write_idx);
        }

        if (sys->va_pages()[target_idx]._state == UDATA_SWAP)
        {
            // UDATA_SWAP
            page = read_back_page(sys, target_idx);

            uffdio_copy.src = (unsigned long) page;
            uffdio_copy.dst = (unsigned long) sys->va_pages()[target_idx]._va_start;
            uffdio_copy.len = sys->page_size();
            uffdio_copy.mode = 0;
            uffdio_copy.copy = 0;

            if (ioctl(sys->uffd(), UFFDIO_COPY, &uffdio_copy) == -1)
                handle_error("ioctl-UFFDIO_COPY");

            munmap(page, sys->page_size());  // 释放buffer内存
        } else {
            // UDATA_UNUSED
#ifdef DEBUG
           fprintf(stderr, "[Stub] this page haven't been used\n");
#endif
            // page = mmap(NULL, sys->page_size(), PROT_READ | PROT_WRITE,
            //             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            // if (page == MAP_FAILED)
            //     handle_error("handler->mmap");

            // memset(page, 0, sys->page_size());

            struct uffdio_zeropage uffdio_zeropage;
            uffdio_zeropage.range.start = (unsigned long) sys->va_pages()[target_idx]._va_start;
            uffdio_zeropage.range.len = sys->page_size();
            uffdio_zeropage.mode = 0;
            uffdio_zeropage.zeropage = 0;

            if (ioctl(sys->uffd(), UFFDIO_ZEROPAGE, &uffdio_zeropage) == -1)
                handle_error("ioctl-UFFDIO_ZEROPAGE");
            
            sys->set_udata_state(target_idx, UDATA_USING);
        }

        // uffdio_copy.src = (unsigned long) page;
        // uffdio_copy.dst = (unsigned long) sys->va_pages()[target_idx]._va_start;
        // uffdio_copy.len = sys->page_size();
        // uffdio_copy.mode = 0;
        // uffdio_copy.copy = 0;

        // if (ioctl(sys->uffd(), UFFDIO_COPY, &uffdio_copy) == -1)
        //     handle_error("ioctl-UFFDIO_COPY");

        // munmap(page, sys->page_size());  // 释放buffer内存

        sys->set_enable(ENABLE);

    }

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

static void
handler(int sig, siginfo_t *si, void *unused)
{
    fprintf(stderr, "Got SIGSEGV at address: %p\n", si->si_addr);
    
    // int page_size = sysconf(_SC_PAGE_SIZE);
    // void * start = (void *)(((unsigned long)si->si_addr) & ~(page_size - 1));
    // int rv = mprotect(start, page_size, PROT_READ | PROT_WRITE);

    // if( rv != 0)
    //     handle_error("mprotect failed");

    exit(EXIT_FAILURE);
}