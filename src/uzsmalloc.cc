/**
 * uzsmalloc.cc
*/

#include <unordered_map>

#include <mutex>
#include <signal.h>
#include <unistd.h>
#include <inttypes.h>
#include <sys/types.h>
#include <vector>
#include <sys/mman.h>
#include <stdlib.h>
#include <pthread.h>
#include <errno.h>
#include <sys/syscall.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <poll.h>
#include <zlib.h>

#include "uzsmain.h"
#include "uzsmalloc.h"

/* ----------- File Global Variables ----------------------------- */
/* Config */
static int uzs_malloc_inited = UZS_FALSE;
static char *uzswap_path;

/* Runtime */
static long uzs_page_size = 0;
static long uzs_uffd = 0;
static pthread_t uzs_thr;

static uzs_list *uzs_page_list = nullptr;
static std::vector<file_entry *> *file_page_list = nullptr;

/* ----------- Local Functions ----------------------------------- */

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

static void init_entry(uzs_entry *new_entry, void *va_start, size_t alloc_size,
    void *sys_start, size_t sys_size, void *page_addr, size_t pa_start, size_t pa_size, int state)
{
    new_entry->va_start = va_start;
    new_entry->alloc_size = alloc_size;
    new_entry->sys_start = sys_start;
    new_entry->sys_size = sys_size;
    new_entry->page_addr = page_addr;
    new_entry->pa_start = pa_start;
    new_entry->pa_size = pa_size;
    new_entry->state = state;
}

static void init_file_entry(file_entry *new_entry, void *page_addr, size_t pa_start, int state)
{
    new_entry->page_addr = page_addr;
    new_entry->pa_start = pa_start;
    new_entry->state = state;
}

void free_file_entry(std::vector<file_entry *> *file_page_list, void* target_addr)
{
    if (file_page_list == nullptr)
        return;

    for(int i = 0; i < file_page_list->size(); i++)
    {
        if (file_page_list->at(i)->page_addr == target_addr)
        {
            file_page_list->at(i)->state = ENTRY_FREE;
            file_page_list->at(i)->page_addr = nullptr;
            break;
        }
    }
}

/**
 * apply for 3000B memory, and page_size is 4096B return 1*page_size = 4096
 * apply for 3000B memory, and page_size is 4096B return 2*page_size = 8192
 * 
 */
static inline size_t uzs_round_up(size_t num_to_round, size_t multiple)
{
    if (multiple == 0) return num_to_round;

    int remainder = num_to_round % multiple;
    if (remainder == 0) return num_to_round;

    return (num_to_round + multiple - remainder);
}

static void
write_uzswap(uzs_list *page_list, void *page_addr)
{
    // 1. 压缩数据
    size_t compress_size = uzs_page_size;
    unsigned char compress_buf[uzs_page_size];
    // compress(compress_buf, &compress_size, (unsigned char *)(page_addr), uzs_page_size);

    uzs_entry *target_page_entry = uzs_find_by_page_addr(page_list, page_addr);
    if (target_page_entry == nullptr)
        handle_error("write uzswap error");
    
    // 2. 写入页面内存
    void *ptr = page_addr;
    size_t size = compress_size;
    int uzsfd;
    long offset_l = -1;

    // 3. 打开UZSWAP
    uzsfd = open(uzswap_path, O_RDWR);
    if (uzsfd == -1)
        handle_error("open file error");

    // 4.在mapping里面找到可以使用的block 或者 使用新开辟的空间
    if (file_page_list == nullptr)
        handle_error("file page list not init!");

    for(int i = 0; i < file_page_list->size(); i++){
        if (file_page_list->at(i)->state == ENTRY_FREE){
            offset_l = file_page_list->at(i)->pa_start;
            file_page_list->at(i)->page_addr = page_addr;
            file_page_list->at(i)->state = ENTRY_USING;
            break;
        }
    }

    if (offset_l < 0){
        // 需要开辟新的空间了
        off_t currpos = lseek(uzsfd, 0, SEEK_END);

        if (currpos == -1)
            handle_error("write_uzswap->lseek");
        file_entry *new_region = (file_entry *)__libc_malloc(sizeof(file_entry));
        init_file_entry(new_region, page_addr, currpos, ENTRY_USING);
        fprintf(stderr, "1d!\n");
        file_page_list->push_back(new_region);
        fprintf(stderr, "1d!\n");
    }else {
        off_t currpos = lseek(uzsfd, offset_l, SEEK_SET);
        if (currpos == -1)
            handle_error("write_uzswap->lseek");
    }
    
    
    // 5. 写入内容，不够page_size的整数倍补齐
    size_t s = write(uzsfd, ptr, size);
    if (s < uzs_page_size){
        char buf[uzs_page_size - s] = {' '};
        s += write(uzsfd, buf, uzs_page_size - s);
    }

    if (s != uzs_page_size){
        if (s == -1)
            handle_error("write_uzswap->write");
        
        handle_error("write_uzswap->partial write");
    }

    close(uzsfd);

    // 5. 释放内存
    if (release_pa(target_page_entry->page_addr, uzs_page_size) != 0)
        handle_error("write_uzswap->release_memory");

}

// static void
// write_uzswap(uzs_list *page_list, void *page_addr)
// {
//     // 1. 压缩数据
//     size_t compress_size = uzs_page_size;
//     unsigned char compress_buf[uzs_page_size];
//     // compress(compress_buf, &compress_size, (unsigned char *)(page_addr), uzs_page_size);

//     uzs_entry *target_page_entry = uzs_find_by_page_addr(page_list, page_addr);
//     if (target_page_entry == nullptr)
//         handle_error("write uzswap error");

//     // 2. 写入信息
//     void *ptr;
//     // ptr = compress_buf;
//     ptr = page_addr;
//     size_t n;
//     int size = 1;

//     FILE *uzswap_fd;
//     struct stat uzswap_stat;
//     size_t s;
//     size_t file_size;

//     // 3. 打开UZSWAP，并检查文件状态
//     // int fd2 = open(uzswap_path, O_RDWR);
//     fprintf(stderr, "1WP->%p+%s\n", page_addr, uzswap_path);

//     uzswap_fd = fopen(uzswap_path, "r+");
//     fprintf(stderr, "1WP->%p\n", page_addr);

//     if (uzswap_fd == nullptr)
//         handle_error("write_uzswap->fopen");

//     fseek(uzswap_fd, 0, SEEK_END);

//     file_size = ftell(uzswap_fd);

//     if (file_size == -1)
//         handle_error("write_uzswap->ftell");    
                
//     fprintf(stderr, "WP->%p\n", page_addr);

//     // 2.在mapping里面找到可以使用的block 或者 使用新开辟的空间
//     long offset = -1;
//     int i;
//     for(i = 0; i < file_page_list->size(); i++){
//         if (file_page_list->at(i)->state == ENTRY_FREE){
//             offset = i * uzs_page_size;
//             break;
//         }
//     }

//     if (offset < 0){
//         // 需要开辟新的空间了
//         offset = file_size;
//         file_entry *new_region = (file_entry *)malloc(sizeof(file_entry));
//         init_file_entry(new_region, page_addr, offset, ENTRY_USING);
//         file_page_list->push_back(new_region);
//     }else {
//         file_page_list->at(i)->page_addr = page_addr;
//         file_page_list->at(i)->state = ENTRY_USING;
//     }

//     target_page_entry->pa_size = compress_size;
//     target_page_entry->pa_start = offset;

//     n = target_page_entry->pa_size;

//     // 3. 定位文件的写入位置
//     if (fseek(uzswap_fd, offset, SEEK_SET) != 0)
//         handle_error("write_uzswap->fseek");

//     // 4. 写入内容，不够page_size的整数倍补齐
//     s = fwrite(ptr, size, n, uzswap_fd);
//     if (size * n < uzs_page_size){
//         char buf[uzs_page_size - size*n] = {' '};
//         s += fwrite(buf, 1, uzs_page_size-size*n, uzswap_fd);
//     }

//     if (s != uzs_page_size){
//         if (s == -1)
//             handle_error("write_uzswap->write");
        
//         handle_error("write_uzswap->partial write");
//     }

//     fclose(uzswap_fd);

//     // 5. 释放内存
//     if (release_pa(target_page_entry->page_addr, uzs_page_size) != 0)
//         handle_error("write_uzswap->release_memory");

// }

static void *
read_back_page(uzs_list *page_list, void *page_addr)
{
    uzs_entry *target_page_entry = uzs_find_by_page_addr(page_list, page_addr);
    void *ptr;
    long offset = -1;

    // 1. 找到该page在uzswap中的位置
    file_entry *target_file_entry = nullptr;
    for (int i = 0; i < file_page_list->size(); i++)
    {
        if (file_page_list->at(i)->page_addr == page_addr){
            target_file_entry = file_page_list->at(i);
            break;
        }
    }
    if (target_file_entry == nullptr)
        handle_error("read page back uzswap -> target_file_entry");
    
    offset = target_file_entry->pa_start;
    if (offset < 0)
        handle_error("read page back uzswap -> entry offset");

    // 2. 打开文件，并把数据映射到内存中, mmap是以page size为单位的
    int fd = open(uzswap_path, O_RDWR);
    ptr = mmap(NULL, uzs_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, offset);
    if (ptr == MAP_FAILED)
        handle_error("read back mmap");

    // 3. 解压缩
    size_t uncompress_size;
    void *uncompress_ptr = malloc(uzs_page_size);
    // uncompress((unsigned char *)uncompress_ptr, &uncompress_size, (unsigned char *)ptr, uzs_find_by_page_addr(uzs_page_list, page_addr)->pa_size);

    // 4. 关闭文件
    close(fd);
    // munmap(ptr, uzs_page_size);

    // 5. 调整元数据
    uzs_find_by_page_addr(uzs_page_list, page_addr)->pa_size = 0;
    uzs_find_by_page_addr(uzs_page_list, page_addr)->pa_start = 0;
    target_file_entry->page_addr = nullptr;
    target_file_entry->state = UDATA_UNUSED;

    return ptr;
    // return uncompress_ptr;

}

static inline void *get_page_start(void *addr)
{
    return (void*)((uint64_t)addr & ~(uzs_page_size-1));
}

int resume_with_mprotect_rw(void* addr, uint64_t length)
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

static void sig_handler(int sig, siginfo_t *si, void *unused)
{
    
    fprintf(stderr, "Got SIGSEGV at address: %p, code: %d errno: %d\n", si->si_addr, si->si_code, si->si_errno);
    resume_with_mprotect_rw(si->si_addr, uzs_page_size);
}

static void register_sig()
{
    struct sigaction sa;

    sa.sa_flags = SA_RESTART;
    sa.sa_handler = NULL;
    sa.sa_sigaction = sig_handler;
    sa.sa_flags |= SA_SIGINFO;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGSEGV, &sa, NULL) == -1)
        handle_error("sigaction");
}

static void * default_handler_thread(void *arg)
{
    static struct uffd_msg msg;
    static int times = 1;

    ssize_t nread;
    unsigned long long trigger_addr;
    unsigned long long target_page_start;

    for(;;) {
        uzs_entry *new_data;

        struct pollfd pollfd;
        int nready;
        pollfd.fd = uzs_uffd;
        pollfd.events = POLLIN;
        
        nready = poll(&pollfd, 1, -1);
        if (nready == -1)
            handle_error("poll");

        nread = read(uzs_uffd, &msg, sizeof(msg));
        if (nread == 0) {
            fprintf(stderr, "EOF on userfaultfd!\n");
            exit(EXIT_FAILURE);
        }

        if (nread == -1)
            handle_error("default_handler_thread at nread");

        // uzs_malloc_inited = UZS_FALSE;

        trigger_addr = msg.arg.pagefault.address;
        // page_addr (Linux 5.13 before: trigger_addr != target_page_start)
        target_page_start = (unsigned long long)get_page_start((void *)trigger_addr);

        // 不管发生了什么event，都检查内存使用情况
        // while (check_using_pages(uzs_page_list) >= 2){
        //     // 需要先写入一个page，空出位置
        //     // 选择第一个USING状态的page进行写入

        //     uzs_list_node *tmp = uzs_page_list->head->next;
        //     while (tmp != nullptr)
        //     {
        //         if (tmp->data->state == UDATA_USING && tmp->data->page_addr != (void *)target_page_start)
        //             break;
        //         tmp = tmp->next;
        //     }
        //     write_uzswap(uzs_page_list, tmp->data->page_addr);
        //     uzs_find_by_page_addr(uzs_page_list, tmp->data->page_addr)->state = UDATA_SWAP;
        // }
        fprintf(stderr, "PF at %p\n", target_page_start);
        if (msg.event == UFFD_EVENT_PAGEFAULT)
        {
            fprintf(stderr, "P->%p\n", (void *)target_page_start);

            new_data = uzs_find_by_page_addr(uzs_page_list, (void *)target_page_start);
            if (new_data == nullptr){
                handle_error("handler cannot found target page addr");
            }
            
            if (new_data->state == UDATA_SWAP){
                void *target_page = read_back_page(uzs_page_list, (void *)target_page_start);

                if (target_page == nullptr)
                    handle_error("handler read_back_page");

                struct uffdio_copy uffdio_copy;
                uffdio_copy.src = (unsigned long) target_page;
                uffdio_copy.dst = target_page_start;
                uffdio_copy.len = uzs_page_size;
                uffdio_copy.mode = 0;
                uffdio_copy.copy = 0;

                if (ioctl(uzs_uffd, UFFDIO_COPY, &uffdio_copy) == -1)
                    handle_error("ioctl-UFFDIO_COPY");
                
                munmap(target_page, uzs_page_size);  // 释放buffer内存

            } else {
                struct uffdio_zeropage uffdio_zeropage;

                uffdio_zeropage.range.start = target_page_start;
                uffdio_zeropage.range.len = uzs_page_size;
                uffdio_zeropage.mode = 0;
                uffdio_zeropage.zeropage = 0;

                if (ioctl(uzs_uffd, UFFDIO_ZEROPAGE, &uffdio_zeropage) == -1)
                    handle_error("ioctl-UFFDIO_ZEROPAGE");
            }
            new_data->state = UDATA_USING;
        }
        else 
        {
            handle_error("Unexpected event on userfaultfd");
        }

        // uzs_malloc_inited = UZS_TRUE;

    }

    return NULL;
}



/* ----------- Global Functions ---------------------------------- */
void uzs_malloc_init(char *path)
{
    // 初始化uzswap
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO);
    if(fd==-1)
        handle_error("open file error");
    close(fd);

    // 初始化参数
    uzswap_path = path;
    uzs_page_size = sysconf(_SC_PAGE_SIZE);
    uzs_uffd = register_uffd();
    
    uzs_page_list = uzs_list_init();
    file_page_list = (std::vector<file_entry *> *)malloc(sizeof(std::vector<file_entry *>));

    // 开启handler, TODO 传哪些参数，共享内存
    int s = pthread_create(&uzs_thr, NULL, default_handler_thread, (void *)uzs_uffd);
    if (s != 0){
        errno = s;
        handle_error("pthread_create");
    }

    // 注册signel的handler
    register_sig();

    uzs_malloc_inited = UZS_TRUE;
}

void uzs_malloc_cleanup()
{
    uzs_malloc_inited = UZS_FALSE;
}

/**
 *      |<------------- N pages ------------->|
 *      | - - - - - - - - - ------------------|
 *      |   (pad to page)   | User Allocation |
 *      | - - - - - - - - - ------------------|
 *      ^                   ^
 *      |                   |
 *   sys_ptr               ptr
 */
void* uzs_malloc(size_t size)
{
    fprintf(stderr, "malloc for %ld\n", size);
    if (uzs_malloc_inited == UZS_FALSE || size <= 0)
        return malloc(size);
    
    /* allocate n page */
    void *ptr = nullptr;
    void *sys_ptr = nullptr;

    size_t sys_size = uzs_round_up(size, uzs_page_size);

    // 申请内存
    sys_ptr = mmap(NULL, sys_size, \
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (sys_ptr == nullptr)
        handle_error("mmap error");

    ptr = sys_ptr + (sys_size - size);

    // 向uffd注册range
    register_range(uzs_uffd, sys_ptr, sys_size);
    
    // 把申请的内存信息保存到pagelist中
    for (int i=0; i < sys_size / uzs_page_size; i++)
    {
        uzs_entry *new_entry = (uzs_entry *)malloc(sizeof(uzs_entry));
        void *page_addr = sys_ptr + i * uzs_page_size;
        init_entry(new_entry, ptr, size, sys_ptr, sys_size, page_addr, 0, 0, UDATA_UNUSED);
        uzs_insert(uzs_page_list, new_entry);

        // ((char *)page_addr)[0] = ' ';

    }

    // 向uffd注册range, 放在后面注册就难触发PF的handler了
    // register_range(uzs_uffd, sys_ptr, sys_size);
    
    // fprintf(stderr, "[+] sys_ptr=%p, sys_size=%ld, user_ptr=%p, size=%ld\n", sys_ptr, sys_size, ptr, size);
    return ptr;
}

void uzs_free(void* ptr)
{
    // 在pagetable里面找到对应的entry
    if (uzs_page_list == nullptr || ptr == nullptr)
    {
        free(ptr);
        return;
    }

    uzs_entry *target = uzs_find_by_page_addr(uzs_page_list, get_page_start(ptr));
    if (target == nullptr)
    {
        // 没有找到就使用原生的free
        free(ptr);
        return;
    }

    void *target_va = target->va_start;
    void *sys_start = target->sys_start;

    // 修改pagelist
    if (uzs_delete_by_va(uzs_page_list, target_va) == UZS_FALSE)
        handle_error("free error at uzs_delete_by_va");


    // 解除uffd的监听
    unregister_range(uzs_uffd, sys_start, target->sys_size);

    // 释放内存
    // fprintf(stderr, "[+] free at %p\n", sys_start);
    munmap(sys_start, target->sys_size);

}

void* uzs_realloc(void* ptr, size_t size)
{

    if (ptr == nullptr)
    {
        return uzs_malloc(size);
    }

    if (size == 0)
    {
        uzs_free(ptr);
        return nullptr;
    }

    uzs_entry *old_entry = uzs_find_by_va(uzs_page_list, ptr);
    if (old_entry != nullptr)
    {
        // malloc新内存空间
        void* new_ptr = uzs_malloc(size);
        if (new_ptr != nullptr)
        {
            // copy内容到新地址空间
            size_t copy_size = size > old_entry->alloc_size ? old_entry->alloc_size : size;
            memcpy(new_ptr, old_entry->va_start, copy_size);
        }

        // 释放原地址空间
        uzs_free(ptr);

        // fprintf(stderr, "[+] realloc new address at %p\n", new_ptr);
        return new_ptr;
    }
    else
    {
        return realloc(ptr, size);
    }


}

/* ----------- Local Function Prototypes ------------------------ */

uzs_list* uzs_list_init()
{
    uzs_list *list = (uzs_list *)malloc(sizeof(uzs_list));
    uzs_list_node *head = (uzs_list_node *)malloc(sizeof(uzs_list_node));

    head->data = nullptr;
    head->next = nullptr;

    list->head = head;
    list->node_nums = 0;
    // list->using_pages = 0;

    return list;
}

void uzs_insert(uzs_list *page_list, uzs_entry *data)
{
    // 创建新的node
    uzs_list_node *new_node = (uzs_list_node *)malloc(sizeof(uzs_list_node));
    new_node->data = data;
    new_node->next = nullptr;

    // 尾插法
    uzs_list_node *tmp = page_list->head;
    while (tmp->next != nullptr)
    {
        tmp = tmp->next;
    }
    tmp->next = new_node; 

    page_list->node_nums += 1;
}

int uzs_delete_by_va(uzs_list *page_list, void* va_start)
{
    if (page_list == nullptr || page_list->node_nums == 0 || va_start == nullptr)
        return UZS_FALSE;
    
    uzs_list_node *target, *target_pre;
    target_pre = page_list->head;
    target = target_pre->next;

    while (target != nullptr)
    {
        // 一次删除所有va_start相同的page
        if (target->data->va_start == va_start)
        {
            target_pre->next = target->next;
            free_file_entry(file_page_list, target->data->page_addr);
            free(target);
            page_list->node_nums -= 1;

        } 
        else
        {
            target_pre = target;
        }
        target = target_pre->next;
    }

    return UZS_TRUE;
}

uzs_entry *uzs_find_by_page_addr(const uzs_list *page_list, void* page_addr)
{
    if (page_addr == nullptr || page_list == nullptr || page_list->node_nums == 0)
        return nullptr;

    uzs_list_node *tmp = page_list->head->next;

    while(tmp != nullptr)
    {
        if (tmp->data->page_addr == page_addr)
            return tmp->data;
        tmp = tmp->next;
    }

    return nullptr;
}

// arbitrary
uzs_entry *uzs_find_by_va(const uzs_list *page_list, void* va_start)
{
    if (va_start == nullptr || page_list == nullptr || page_list->node_nums == 0)
        return nullptr;

    uzs_list_node *tmp = page_list->head->next;

    while(tmp != nullptr)
    {
        if (tmp->data->va_start == va_start)
            return tmp->data;
        tmp = tmp->next;
    }

    return nullptr;
}

void show_list(const uzs_list *page_list)
{
    if (page_list == nullptr)
        return;

    fprintf(stderr, "PAGE LIST(%ld nodes):\n", page_list->node_nums);
    uzs_list_node *tmp = page_list->head->next;
    fprintf(stderr, "[================================================]\n");

    int idx = 1;
    while (tmp != nullptr)
    {
        fprintf(stderr, "(%4d)[%p] state=%d\n", idx, tmp->data->page_addr, tmp->data->state);
        fprintf(stderr, "      va_start (size=%10ld):%p\n", tmp->data->alloc_size, tmp->data->va_start);
        fprintf(stderr, "      sys_start(size=%10ld):%p\n", tmp->data->sys_size, tmp->data->sys_start);
        fprintf(stderr, "      pa_start (size=%10ld):%ld\n", tmp->data->pa_size, tmp->data->pa_start);
        fprintf(stderr, "------------------------------------------------\n");   
        tmp = tmp->next;
        idx++;
    }
    fprintf(stderr, "[================================================]\n");

}

size_t check_using_pages(const uzs_list *page_list)
{
    if (page_list == nullptr)
        return 0;
    
    uzs_list_node *tmp = page_list->head->next;

    int nums = 0;
    while (tmp != nullptr)
    {
        if (tmp->data->state == UDATA_USING)
            nums += 1;
        tmp = tmp->next;
    }

    return nums;
}