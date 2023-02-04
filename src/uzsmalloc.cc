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
    if (sys == NULL || size == 0)
        __libc_malloc(size);
    
    // allocate n page
    void *ptr;
    size_t actual_size = uzs_round_up(size, sys->page_size);
    // fprintf(stderr, "[-]malloc for %ld\n", size);
    // apply for memory
    ptr = mmap(NULL, actual_size, \
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    
    // register with uffd
    register_range(sys->uffd, ptr, actual_size);

    // save uzs_entry
    uzs_entry *entry = (uzs_entry *)__libc_malloc(sizeof(uzs_entry));
    init_entry(entry);
    update_entry_data(entry, ptr, size, actual_size);
    insert_entry(sys->pt, entry);
    init_using_pages(entry);

    return ptr;
}

void uzs_free(uzs_libc *sys, void* ptr)
{
    if (sys == NULL || ptr == NULL)
        return __libc_free(ptr);
    
    uzs_entry *target_entry = find_entry_by_va(sys->pt, ptr);
    if (target_entry == NULL)
        return __libc_free(ptr);
    
    // 解除uffd的监听
    unregister_range(sys->uffd, target_entry->data.va_start, target_entry->data.actual_size);
    // 释放内存
    munmap(target_entry->data.va_start, target_entry->data.actual_size);

    // 修改page_table 和 file_pagetable
    file_page *first = delete_entry_by_va(sys->pt, ptr);
    if (first != NULL)
        flush_file_pages_by_pt(sys->fpt, first);
}

void *uzs_realloc(uzs_libc *sys, void* ptr, size_t size)
{
    if (ptr == NULL)
        return uzs_malloc(sys, size);
    
    if (size == 0)
    {
        uzs_free(sys, ptr);
        return NULL;
    }

    uzs_entry *old = find_entry_by_va(sys->pt, ptr);
    if (old != NULL)
    {
        // malloc 新的空间
        void *newp = uzs_malloc(sys, size);
        if (newp != NULL)
        {
            // copy内容到新的地址
            size_t copy_size = size > old->data.alloc_len ? old->data.alloc_len : size;
            memcpy(newp, old->data.va_start, copy_size);
        }

        // 释放原空间
        uzs_free(sys, ptr);

        return newp;
    }
    else
    {
        return __libc_realloc(ptr, size);
    }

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

static void *uffd_handler_thread(void *arg)
{
    static struct uffd_msg msg;
    ssize_t nread;
    uzs_libc *sys = (uzs_libc *)arg;

    unsigned long long pf_addr;
    unsigned long long target_va;

    for(;;){
        struct pollfd pollfd;
        int nready;
        pollfd.fd = sys->uffd;
        pollfd.events = POLLIN;

        nready = poll(&pollfd, 1, -1);
        if (nready == -1)
            handle_error("poll");

        nread = read(sys->uffd, &msg, sizeof(msg));
        if (nread == 0) 
            handle_error("EOF on userfaultfd!");
        if (nread == -1)
            handle_error("uffd_handler_thread at nread");
    
        // sys->enable = SYS_DISABLE;

        pf_addr = msg.arg.pagefault.address;
        target_va = (unsigned long long)get_page_start((void *)pf_addr);
        // fprintf(stderr, "[-]uffd at %p\n", (void *)pf_addr);
        // 检查内存使用情况，进行swap
        if (sys->pt->all_using_pages < 0)
            handle_error("uffd_handler_thread: sys->pt->all_using_pages < 0");

        // redis：1000
        // spark：300,000
        // tensorflow: 40,000
        if (sys->pt->all_using_pages >= 1000) {
            // 选择目标页面
            select_page2swap(sys, (void *)target_va);
        }

        if (msg.event == UFFD_EVENT_PAGEFAULT)
        {
            uzs_entry *new_data = find_entry_contain_va(sys->pt, (void *)target_va);
            if (new_data == NULL)
                handle_error("uffd_handler_thread: new_data == NULL");
            
            uzs_page *target_pg = find_page_by_va(new_data, (void *)target_va);
            if (target_pg == NULL)
                handle_error("uffd_handler_thread: new_pg == NULL");

            if (target_pg->state == PAGE_SWAP){
                // SWAP状态
                void *target_page = read_back_uzswap(sys, new_data, target_pg);
                if (target_page == NULL)
                    handle_error("uffd_handler_thread: target_page == NULL");

                struct uffdio_copy uffdio_copy;
                uffdio_copy.src = (unsigned long) target_page;
                uffdio_copy.dst = target_va;
                uffdio_copy.len = sys->page_size;
                uffdio_copy.mode = 0;
                uffdio_copy.copy = 0;

                if (ioctl(sys->uffd, UFFDIO_COPY, &uffdio_copy) == -1)
                    handle_error("ioctl-UFFDIO_COPY");
                
                __libc_free(target_page);  // 释放buffer内存                
            } 
            else 
            {
                struct uffdio_zeropage uffdio_zeropage;

                uffdio_zeropage.range.start = target_va;
                uffdio_zeropage.range.len = sys->page_size;
                uffdio_zeropage.mode = 0;
                uffdio_zeropage.zeropage = 0;

                if (ioctl(sys->uffd, UFFDIO_ZEROPAGE, &uffdio_zeropage) == -1)
                    handle_error("ioctl-UFFDIO_ZEROPAGE");
            }

            // 修改page的state
            target_pg->state = PAGE_USING;
            sys->pt->all_using_pages += 1;
        }
        else 
        {
            handle_error("Unexpected event on userfaultfd");
        }

        // sys->enable = SYS_ENABLE;

    }
    return NULL;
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

int contains_va(void *vstart, size_t len, void *target)
{
    if (vstart == NULL || target == NULL)
        handle_error("contains_va: vstart == NULL || target == NULL");

    if (vstart <= target && target < vstart + len)
        return 0;
    return -1;
}

static inline void select_page2swap(uzs_libc *sys, void *target_va)
{
    if (sys == NULL || target_va == NULL)
        handle_error("select_page2swap: sys == NULL || target_va == NULL");

    uzs_entry *selected = sys->pt->headnode->next;
    uzs_page *tmp_page;

    while (selected != NULL)
    {
        // 找到USING且va!=target_va的page
        tmp_page = selected->using_pages;
        while (tmp_page != NULL)
        {
            if (tmp_page->state == PAGE_USING && tmp_page->addr != target_va)
                break;
            tmp_page = tmp_page->next;
        }        
        if (tmp_page != NULL)
            break;
        selected = selected->next;
    }

    if (selected == NULL || tmp_page == NULL)
        handle_error("select_page2swap: selected == NULL || tmp_page == NULL");
    
    // 写入文件
    write_uzswap(sys, selected, tmp_page);

    // 更新数据
    sys->pt->all_using_pages -= 1;
}

static inline void select_fileloc2write(uzs_libc *sys, uzs_entry *tentry, uzs_page *tpage, size_t file_len, int fd)
{
    long offset_L = -1;

    // 1.寻找一个UNUSED的file_page或者新建一个
    file_page *target_pre;
    if (sys->fpt == NULL || tentry == NULL)
        handle_error("select_fileloc2write: sys->fpt == NULL || tentry == NULL");
    
    target_pre = sys->fpt->headnode;
    int cot = 0;
    while (target_pre->next != NULL)
    {
        if (target_pre->next->data.state == UZSWAP_UNUSED)
        {
            offset_L = cot * sys->page_size;
            break;
        }
        target_pre = target_pre->next;
        cot += 1;
    }
    
    if (offset_L == -1)
    {
        // 需要新的file_page，此时target_pre->next == NULL
        file_page *new_target = (file_page *)__libc_malloc(sizeof(file_page));
        init_file_page(new_target);
        new_target->prior = target_pre;
        target_pre->next = new_target;
    }

    // 2. 修改file_page
    target_pre->next->data.va_start = tpage->addr;
    target_pre->next->data.file_start = cot * sys->page_size;
    target_pre->next->data.file_len = file_len;
    target_pre->next->data.state = UZSWAP_USING;

    // 3. 修改entry的fp_data链表
    target_pre->next->same_va_next_page = tentry->fp_data.first;
    tentry->fp_data.first = target_pre->next;
    tentry->fp_data.swap_nums += 1;

    // 4. 修改文件的偏移量
    off_t curops;
    if (offset_L == -1)
    {
        curops = lseek(fd, 0, SEEK_END);
    }
    else
    {
        curops = lseek(fd, offset_L, SEEK_SET);
    }
    if (curops == -1)
        handle_error("select_fileloc2write: curops == -1");
}

static inline void write_uzswap(uzs_libc *sys,  uzs_entry *tentry, uzs_page *tpage)
{
    if (sys == NULL || tentry == NULL || tpage == NULL)
        handle_error("write_uzswap: sys == NULL || tentry == NULL || tpage == NULL");

    // 1. 压缩数据
    // (1) zlib
    // size_t compress_size = compressBound(sys->page_size);
    // unsigned char *compress_buf = (unsigned char
    // *)__libc_malloc(compress_size*sizeof(unsigned char)); sys->enable =
    // SYS_DISABLE; compress(compress_buf, &compress_size, (unsigned char
    // *)(tpage->addr), sys->page_size); sys->enable = SYS_ENABLE; if
    // (compress_size > sys->page_size)
    //     handle_error("write_uzswap: compress_size > sys->page_size");

    // (2) non
    // size_t compress_size = sys->page_size;
    // unsigned char *compress_buf =
    //     (unsigned char *)__libc_malloc(compress_size * sizeof(unsigned
    //     char));
    // sys->enable = SYS_DISABLE;
    // memcpy(compress_buf, tpage->addr, compress_size);
    // sys->enable = SYS_ENABLE;

    // (3) lzo1x
    // size_t compress_size = sys->page_size;
    // unsigned char *compress_buf =
    //     (unsigned char *)__libc_malloc(compress_size * sizeof(unsigned
    //     char));
    // lzo_voidp wrkmem = (lzo_voidp)__libc_malloc(LZO1X_1_MEM_COMPRESS);

    // sys->enable = SYS_DISABLE;
    // int r = lzo1x_1_compress(
    //     (lzo_bytep)tpage->addr,
    //     sys->page_size,
    //     compress_buf,
    //     &compress_size,
    //     wrkmem
    // );
    // sys->enable = SYS_ENABLE;
    // if (r != LZO_E_OK)
    //     handle_error("internal error - compression failed");
    // if (compress_size > sys->page_size)
    //     handle_error("write_uzswap: compress_size > sys->page_size");
    // __libc_free(wrkmem);

    // (4) lz4
    size_t compress_size = LZ4_compressBound(sys->page_size);
    unsigned char *compress_buf =
        (unsigned char *)__libc_malloc(compress_size * sizeof(unsigned char));
    sys->enable = SYS_DISABLE;
    compress_size = LZ4_compress_default(
        (char *)tpage->addr, (char *)compress_buf, sys->page_size, compress_size
    );
    sys->enable = SYS_ENABLE;
    if (compress_size > sys->page_size)
        handle_error("write_uzswap: compress_size > sys->page_size");

    sys->pref.compress_times++;
    sys->pref.count_ratio += compress_size * 100.0 / sys->page_size;

    // 2. 打开UZSWAP
    int fd;
    fd = open(sys->uzswap_fp, O_RDWR);
    if (fd == -1)
        handle_error("write_uzswap: fd == -1");

    // 3.在文件中找到放置数据的位置并定位到对应偏移位置（lseek）
    select_fileloc2write(sys, tentry, tpage, compress_size, fd);

    // 4. 写入内存，并补齐为page_size;
    size_t s = write(fd, compress_buf, compress_size);
    if (s < sys->page_size){
        char buf[sys->page_size - s] = {' '};
        s += write(fd, buf, sys->page_size - s);
    }
    if (s < sys->page_size)
        handle_error("write_uzswap: s < sys->page_size");

    // 5.释放内存
    close(fd);
    __libc_free(compress_buf);
    if (release_pa(tpage->addr, sys->page_size) != 0)
        handle_error("write_uzswap->release_memory");

    // 6.修改uzs_page元数据
    tpage->state = PAGE_SWAP;
}

static inline void *read_back_uzswap(uzs_libc *sys, uzs_entry *tentry, uzs_page *tpage)
{
    // 找到对应的 file_page
    file_page *tfpg = NULL;
    tfpg = find_file_page_by_pt_va(sys->fpt, tentry->fp_data.first, tpage->addr);
    if (tfpg == NULL)
        handle_error("read_back_uzswap: tfpg == NULL");

    // 打开文件，映射数据
    long offset = tfpg->data.file_start;
    if (offset < 0)
        handle_error("read_back_uzswap: offset < 0");
    int fd = open(sys->uzswap_fp, O_RDWR);
    if (fd == -1)
        handle_error("read_back_uzswap: fd == -1");
    void *ptr = mmap(NULL, sys->page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, offset);
    if (ptr == MAP_FAILED)
        handle_error("read_back_uzswap: ptr == MAP_FAILED");

    // 解压
    // (1) zlib
    // size_t uncompress_size = sys->page_size;
    // void *uncompress_ptr = __libc_malloc(uncompress_size*sizeof(unsigned
    // char)); sys->enable = SYS_DISABLE; uncompress((unsigned char
    // *)uncompress_ptr, &uncompress_size, (unsigned char *)ptr,
    // tfpg->data.file_len); sys->enable = SYS_ENABLE; if (uncompress_size !=
    // sys->page_size)
    //     handle_error("read_back_uzswap: uncompress_size != sys->page_size");

    // (2) non
    // size_t uncompress_size = sys->page_size;
    // void *uncompress_ptr =
    //     __libc_malloc(uncompress_size * sizeof(unsigned char));
    // sys->enable = SYS_DISABLE;
    // memcpy(uncompress_ptr, ptr, uncompress_size);
    // sys->enable = SYS_ENABLE;

    // (3) lzo1x
    // size_t uncompress_size = sys->page_size;
    // void *uncompress_ptr =
    //     __libc_malloc(uncompress_size * sizeof(unsigned char));
    // sys->enable = SYS_DISABLE;
    // int r = lzo1x_decompress(
    //     (lzo_bytep)ptr,
    //     sys->page_size,
    //     (lzo_bytep)uncompress_ptr,
    //     &uncompress_size,
    //     NULL
    // );
    // sys->enable = SYS_ENABLE;
    // //  FIXME: 这里的判断会报错，但是去掉可以正常运行，奇怪？
    // // if (r != LZO_E_OK)
    // //     handle_error("internal error - decompression failed");

    // (4) lz4
    size_t uncompress_size = sys->page_size;
    void *uncompress_ptr =
        __libc_malloc(uncompress_size * sizeof(unsigned char));
    sys->enable = SYS_DISABLE;
    uncompress_size = LZ4_decompress_safe(
        (char *)ptr, (char *)uncompress_ptr, sys->page_size, uncompress_size
    );
    sys->enable = SYS_ENABLE;

    // 修改entry的数据
    tentry->fp_data.swap_nums -= 1;
    if (tentry->fp_data.first == tfpg)
    {
        tentry->fp_data.first = tfpg->same_va_next_page;
    }
    else
    {
        file_page *tfpg_pre = tentry->fp_data.first;
        while (tfpg_pre->same_va_next_page != NULL)
        {
            if (tfpg_pre->same_va_next_page == tfpg)
                break;
            tfpg_pre = tfpg_pre->same_va_next_page;
        }
        if (tfpg_pre->same_va_next_page != tfpg)
            handle_error("read_back_uzswap: tfpg_pre->same_va_next_page != tfpg");
        tfpg_pre->same_va_next_page = tfpg->same_va_next_page;
    }
    tfpg->same_va_next_page = NULL;

    // 修改page的数据
    tpage->state = PAGE_USING;

    //修改file_page的数据
    tfpg->data.file_len = 0;
    tfpg->data.file_start = 0;
    tfpg->data.va_start = NULL;
    tfpg->data.state = UZSWAP_UNUSED;

    // 关闭文件和munmap
    close(fd);
    munmap(ptr, sys->page_size);

    return uncompress_ptr;
}
