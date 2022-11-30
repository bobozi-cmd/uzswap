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

#include "alloc_old.h"

#ifndef DEBUG
    // #define DEBUG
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

void 
uzswap::set_udata_ua_size(int idx, long ua_size)
{
    if (idx >= 0 && idx < _page_nums)
        _va_pages[idx]._ua_size = ua_size;
}

void
uzswap::set_entry(int idx, void* va_start, long ua_start, int state)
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

static void
write_uzswap(uzswap *sys, int target_idx)
{
    // compress
    size_t compress_size = sys->va_pages()[target_idx]._va_size;
    unsigned char compress_buf[sys->page_size()];
    compress(compress_buf, &compress_size, (unsigned char *)(sys->va_pages()[target_idx]._va_start), sys->va_pages()[target_idx]._va_size);
    
    sys->set_udata_ua_size(target_idx, compress_size);

    udata udata = sys->va_pages()[target_idx];
    printf("compress size: %ld\n", compress_size);
    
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
        handle_error("fopen");

    fseek(uzswap_fd, 0, SEEK_END);
    file_size = ftell(uzswap_fd);
    if (file_size == -1)
        handle_error("ftell");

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
            handle_error("write");

        fprintf(stderr, "partial write\n");
        exit(EXIT_FAILURE);
    }
    fclose(uzswap_fd);

    // 4. 释放内存
#ifdef DEBUG   
    printf("[Stub] Release Memory in %p\n", sys->va_pages()[target_idx]._va_start);
#endif

    if (release_pa(sys->va_pages()[target_idx]._va_start, sys->va_pages()[target_idx]._va_size) != 0)
        handle_error("release_memory");

    // 5. 调整元数据
    sys->set_udata_state(target_idx, UDATA_SWAP);
}

static void *
read_back_page(uzswap *sys, int target_idx)
{
    udata target_udata = sys->va_pages()[target_idx];
    entry target_entry;
    void *ptr;
    long offset = -1;
    int entry_idx;

    // 1. 找到该page在uzswap中的位置
    for (entry_idx = 0; entry_idx < sys->ua_mappings().size(); entry_idx++)
    {
        target_entry = sys->ua_mappings()[entry_idx];
        if (target_entry._state == ENTRY_FREE)
            continue;
        if (target_entry._va_start == target_udata._va_start)
        {
            offset = target_entry._ua_start;
            sys->ua_mappings()[entry_idx]._state = ENTRY_FREE;
            break;
        }
    }

    if (offset < 0)
        handle_error("read page back uzswap -> entry");
    
    // 2. 打开文件，并把数据映射到内存中, mmap是以page size为单位的
    int fd = open(UZSWAP, O_RDWR);
    ptr = mmap(NULL, sys->page_size(), PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, offset);
    if (ptr == MAP_FAILED)
        handle_error("read back mmap");

    // TODO: decompress
    size_t uncompress_size;
    void *uncompress_ptr = malloc(sys->page_size());
    uncompress((unsigned char *)uncompress_ptr, &uncompress_size, (unsigned char *)ptr, target_udata._ua_size);
    printf("uncompress size: %ld\n", uncompress_size);
    // 4. 关闭文件
    close(fd);
    munmap(ptr, sys->page_size());

    // 5. 调整元数据
    sys->set_udata_ua_size(target_idx, -1);
    sys->set_entry(entry_idx, NULL, -1, ENTRY_FREE);

    return uncompress_ptr;
}

static void *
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

#ifdef DEBUG
        printf("\nfault_handler_thread():\n");
        printf("    poll() returns: nready = %d; "
                "POLLIN = %d; POLLERR = %d\n", nready,
                (pollfd.revents & POLLIN) != 0,
                (pollfd.revents & POLLERR) != 0);
#endif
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

#ifdef DEBUG
        /* Display info about the page-fault event. */
        printf("    UFFD_EVENT_PAGEFAULT event: ");
        printf("flags = %"PRIx64"; ", msg.arg.pagefault.flags);
        printf("address = %p\n", target_va);
#endif
        // ------------------------------------
        // UDATA_USING won't trigger a #PF
        // two conditions: UDATA_SWAP or UDATA_UNUSED and < or >=

        if (sys->using_pages() >= sys->max_using_pages()){
            int write_idx;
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
        } else {
            // UDATA_UNUSED
            page = mmap(NULL, sys->page_size(), PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (page == MAP_FAILED)
                handle_error("mmap");

            memset(page, 'A' + fault_cnt % 20, sys->page_size());
            fault_cnt++;
        }

        uffdio_copy.src = (unsigned long) page;
        uffdio_copy.dst = (unsigned long) sys->va_pages()[target_idx]._va_start;
        uffdio_copy.len = sys->page_size();
        uffdio_copy.mode = 0;
        uffdio_copy.copy = 0;

        sys->set_udata_state(target_idx, UDATA_USING);

        if (ioctl(uffd, UFFDIO_COPY, &uffdio_copy) == -1)
            handle_error("ioctl-UFFDIO_COPY");
        
        munmap(page, sys->page_size());  // 释放buffer内存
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
