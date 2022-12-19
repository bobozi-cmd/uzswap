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
    fprintf(stderr, "[-] reg %p\n", start);

    if (ioctl(uffd, UFFDIO_REGISTER, &uffdio_register) == -1)
        handle_error("ioctl-UFFDIO_REGISTER");
}

static void unregister_range(long uffd, void *start, size_t len)
{
    uffdio_range uffdio_range;

    uffdio_range.start = (unsigned long) start;
    uffdio_range.len = len;
    if (ioctl(uffd, UFFDIO_UNREGISTER, &uffdio_range) == -1)
        handle_error("ioctl-UFFDIO_UNREGISTER");    
}

static void * default_handler_thread(void *arg)
{
    static struct uffd_msg msg;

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
        
        switch (msg.event)
        {
        case UFFD_EVENT_PAGEFAULT:
        {
            struct uffdio_zeropage uffdio_zeropage;

            trigger_addr = msg.arg.pagefault.address;
            target_page_start = ((unsigned long)trigger_addr) & ~(uzs_page_size - 1);
            
            uffdio_zeropage.range.start = target_page_start;
            uffdio_zeropage.range.len = uzs_page_size;
            uffdio_zeropage.mode = 0;
            uffdio_zeropage.zeropage = 0;

            if (ioctl(uzs_uffd, UFFDIO_ZEROPAGE, &uffdio_zeropage) == -1)
                handle_error("ioctl-UFFDIO_ZEROPAGE");

            new_data = uzs_find_by_va(uzs_page_list, (void *)target_page_start);
            new_data->state = UDATA_USING;
            uzs_update_by_va(uzs_page_list, (void *)target_page_start, *new_data);
        }break;
        default:
        {
            handle_error("Unexpected event on userfaultfd");
        }break;
        }


    }

    return NULL;
}

static void sig_handler(int sig, siginfo_t *si, void *unused)
{
    
    fprintf(stderr, "Got SIGSEGV at address: %p\n", si->si_addr);

    exit(EXIT_FAILURE);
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
    
    uzs_page_list = (uzs_list *)malloc(sizeof(uzs_list));
    uzs_page_list->head = nullptr;
    uzs_page_list->node_nums = 0;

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
    // int n = size / uzs_page_size;

    // if (n * uzs_page_size < size)
    //     n += 1;
    size_t sys_size = uzs_round_up(size, uzs_page_size);

    // 申请内存，使用mmap会报错
    // ptr = mmap(NULL, n*uzs_page_size, \
    //         PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int rv = posix_memalign(&sys_ptr, uzs_page_size, sys_size);
    assert(sys_ptr != nullptr);
    assert(rv == 0);
    // ptr = malloc(n*uzs_page_size);
    ptr = sys_ptr + (sys_size - size);
    
    // 把申请的内存信息保存到pagelist中
    for (int i=0; i < sys_size / uzs_page_size; i++)
    {
        uzs_entry new_entry = {
            .va_start = ptr,
            .alloc_size = size,
            .sys_start = sys_ptr,
            .sys_size = sys_size,

            .page_addr = sys_ptr + i*uzs_page_size,
            
            .pa_start = 0,
            .pa_size = 0,
            .state = UDATA_UNUSED
        };

        uzs_insert(uzs_page_list, new_entry);
    }

    // 向uffd注册range
    // register_range(uzs_uffd, sys_ptr, sys_size);
    
    fprintf(stderr, "[+] user_ptr=%p, sys_ptr=%p\n", ptr, sys_ptr);
    return ptr;
}

void uzs_free(void* ptr)
{
    // 在pagetable里面找到对应的entry
    uzs_entry *target = uzs_find_by_va(uzs_page_list, ptr);
    if (target == nullptr)
    {
        // 没有找到就使用原生的free
        free(ptr);
        return;
    }

    void *target_va = target->va_start;
    void *sys_start = target->sys_start;
    ssize_t len = target->alloc_size;

    // 修改pagelist
    while (len > 0)
    {
        if (uzs_delete_by_va(uzs_page_list, target_va) == UZS_FALSE)
            handle_error("free error at uzs_delete_by_va");
        len -= uzs_page_size;
    }

    // 解除uffd的监听
    unregister_range(uzs_uffd, sys_start, target->sys_size);

    // 释放内存
    // fprintf(stderr, "[+] free at %p\n", sys_start);
    free(sys_start);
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
            // size_t copy_size = std::min(size, old_entry->alloc_size);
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

void uzs_insert(uzs_list *page_list, uzs_entry data)
{
    // 创建新的node
    uzs_list_node *new_node = (uzs_list_node *)malloc(sizeof(uzs_list_node));
    new_node->data = data;
    new_node->next = nullptr;

    // 尾插法
    if (page_list->node_nums == 0)
    {
        page_list->head = new_node;
    } 
    else 
    {
        uzs_list_node* tmp = page_list->head;
        for (int i = 1; i < page_list->node_nums; i++)
        {
            tmp = tmp->next;
        }
        if (tmp == nullptr || tmp->next != nullptr)
            handle_error("uzs_list node_nums error");
        
        tmp->next = new_node;
    }

    page_list->node_nums += 1;
}

int uzs_delete_by_va(uzs_list *page_list, void* va_start)
{
    if (page_list->node_nums == 0)
        return UZS_FALSE;
    
    uzs_list_node *target=nullptr, *target_pre=nullptr;

    if (page_list->head->data.va_start == va_start)
    {
        // 需要删除的data就在开头
        target = page_list->head;
        page_list->head = target->next;
    }
    else
    {
        target_pre = page_list->head;
        while(target_pre->next != nullptr)
        {
            if (target_pre->next->data.va_start == va_start)
            {
                target = target_pre->next;
                target_pre->next = target->next;
                break;
            }
            target_pre = target_pre->next;
        }
        if (target == nullptr)
            return UZS_FALSE;
    }

    free(target);
    page_list->node_nums -= 1;
    return UZS_TRUE;
}

uzs_entry *uzs_find_by_va(const uzs_list *page_list, void* va_start)
{
    uzs_list_node *tmp = page_list->head;

    while(tmp != nullptr)
    {
        if (tmp->data.va_start == va_start)
            return &(tmp->data);
        tmp = tmp->next;
    }

    return nullptr;
}

void uzs_update_by_va(uzs_list *page_list, void* va_start, uzs_entry new_data)
{
    uzs_list_node *tmp = page_list->head;

    while(tmp != nullptr)
    {
        if (tmp->data.va_start == va_start)
            break;
        tmp = tmp->next;
    }
    if (tmp == nullptr)
        handle_error("update error: not found target va");
    
    tmp->data = new_data;
}

void show_list(const uzs_list *page_list)
{
    fprintf(stderr, "PAGE LIST(%ld nodes):\n", page_list->node_nums);
    fprintf(stderr, "va_start\t\talloc_size\tpa_start\tpa_size\tstate\n", page_list->node_nums);
    uzs_list_node *tmp = page_list->head;
    while (tmp != nullptr)
    {
        fprintf(stderr, "%p\t%ld\t%ld\t%ld\t%d\n", tmp->data.va_start, \
            tmp->data.alloc_size, tmp->data.pa_start, tmp->data.pa_size, tmp->data.state);
        tmp = tmp->next;
    }
}