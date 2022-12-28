/**
 * uzsmalloc.cc
*/

#include <unordered_map>

#include <mutex>
#include <signal.h>
#include <unistd.h>
#include <inttypes.h>
#include <sys/types.h>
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

/* ----------- Local Functions ----------------------------------- */

static long register_uffd()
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

    void *page = mmap(NULL, uzs_page_size, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    
    if (page == MAP_FAILED)
        handle_error("default_handler_thread mmap");
            
    memset(page, ' ', uzs_page_size);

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
        
        switch (msg.event)
        {
        case UFFD_EVENT_PAGEFAULT:
        {
            struct uffdio_zeropage uffdio_zeropage;

            trigger_addr = msg.arg.pagefault.address;
            // page_addr (Linux 5.13 before: trigger_addr != target_page_start)
            target_page_start = (unsigned long long)get_page_start((void *)trigger_addr);
            
            uffdio_zeropage.range.start = target_page_start;
            uffdio_zeropage.range.len = uzs_page_size;
            uffdio_zeropage.mode = 0;
            uffdio_zeropage.zeropage = 0;

            if (ioctl(uzs_uffd, UFFDIO_ZEROPAGE, &uffdio_zeropage) == -1)
                handle_error("ioctl-UFFDIO_ZEROPAGE");

            new_data = uzs_find_by_page_addr(uzs_page_list, (void *)target_page_start);
            if (new_data != nullptr){
                new_data->state = UDATA_USING;
                // uzs_update_by_page_addr(uzs_page_list, (void *)target_page_start, new_data);
            }
            // fprintf(stderr, "[+] UFFD_EVENT_PAGEFAULT at %p\n", trigger_addr);
        }break;
        default:
        {
            handle_error("Unexpected event on userfaultfd");
        }break;
        }

    }

    munmap(page, uzs_page_size);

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
    
    // 把申请的内存信息保存到pagelist中
    for (int i=0; i < sys_size / uzs_page_size; i++)
    {
        uzs_entry *new_entry = (uzs_entry *)malloc(sizeof(uzs_entry));
        void *page_addr = sys_ptr + i * uzs_page_size;
        ((char *)page_addr)[0] = ' ';
        init_entry(new_entry, ptr, size, sys_ptr, sys_size, page_addr, 0, 0, UDATA_UNUSED);
        uzs_insert(uzs_page_list, new_entry);
        // release_pa(page_addr, uzs_page_size);
    }

    // 向uffd注册range
    register_range(uzs_uffd, sys_ptr, sys_size);
    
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

// BigBug this func can find more one entry
void uzs_update_by_page_addr(uzs_list *page_list, void* page_addr, uzs_entry *new_data)
{
//     uzs_list_node *tmp = page_list->head->next;

//     while(tmp != nullptr)
//     {
//         if (tmp->data->page_addr == page_addr)
//             break;
//         tmp = tmp->next;
//     }
//     if (tmp == nullptr)
//         handle_error("update error: not found target va");
    
//     tmp->data = new_data;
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