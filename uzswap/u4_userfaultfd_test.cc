/* userfaultfd_demo.c

    先注册n个page的虚拟地址空间，然后以此访问，触发PF
*/
// g++ -w -c u4_2_1.cc 
// ar crv libu4_2_1.a u4_2_1.o
// g++ -w u4_userfaultfd_test.cc libu4_2_1.a  -o u4userfaultfdtest -lpthread
// sudo ./u4userfaultfdtest 1
#define _GNU_SOURCE
#include <inttypes.h>
#include <sys/types.h>
#include <stdio.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <errno.h>
#include <unistd.h>
#include <stdlib.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <poll.h>

#include "u4_2_1.h"

#define errExit(msg)    do { perror(msg); exit(EXIT_FAILURE); \
                       } while (0)

static int page_size;
uzswap sys;

static void *
fault_handler_thread(void *arg)
{
    static struct uffd_msg msg;   /* Data read from userfaultfd */
    static int fault_cnt = 0;     /* Number of faults so far handled */
    long uffd;                    /* userfaultfd file descriptor */
    static void *page_cache = NULL;
    struct uffdio_copy uffdio_copy;
    ssize_t nread;
    void * target_va;

    uffd = (long) arg;

    for (;;) {
        
        struct pollfd pollfd;
        int nready;
        pollfd.fd = uffd;
        pollfd.events = POLLIN;
        nready = poll(&pollfd, 1, -1);  // 等待PF事件
        if (nready == -1)
            errExit("poll");

        printf("\nfault_handler_thread():\n");
        printf("    poll() returns: nready = %d; "
                "POLLIN = %d; POLLERR = %d\n", nready,
                (pollfd.revents & POLLIN) != 0,
                (pollfd.revents & POLLERR) != 0);
        
        // 1. 获取需要读取的page的va，只处理UFFD_EVENT_PAGEFAULT的情况
        nread = read(uffd, &msg, sizeof(msg));
        if (nread == 0) {
            printf("EOF on userfaultfd!\n");
            exit(EXIT_FAILURE);
        }
        if (nread == -1)
            errExit("read");

        if (msg.event != UFFD_EVENT_PAGEFAULT) {
            fprintf(stderr, "Unexpected event on userfaultfd\n");
            exit(EXIT_FAILURE);
        }

        target_va = (void *)msg.arg.pagefault.address;
        printf("    UFFD_EVENT_PAGEFAULT event: ");
        printf("address = %p\n", target_va);

        // 2. 将内存读取进来
        sys.read_back_uzswap(target_va, NULL);

        // 3. 唤醒主线程
        if (ioctl(uffd, UFFDIO_WAKE, NULL) == -1)
            errExit("ioctl-UFFDIO_WAKE");
    }

}


int
main(int argc, char *argv[])
{

    long uffd;          /* userfaultfd file descriptor */
    void *addr;         /* Start of region handled by userfaultfd */
    uint64_t len;       /* Length of region handled by userfaultfd */
    pthread_t thr;      /* ID of thread that handles page faults */
    struct uffdio_api uffdio_api;
    struct uffdio_register uffdio_register;
    int s;
    int times;

    if (argc != 2) {
        fprintf(stderr, "Usage: %s num-pages\n", argv[0]);
        exit(EXIT_FAILURE);
    }

    times = strtoull(argv[1], NULL, 0);
    page_size = sysconf(_SC_PAGE_SIZE);
    len = times * page_size;

    // 1. 创建并开启userfaultfd对象
    uffd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);
    if (uffd == -1)
        errExit("userfaultfd");

    uffdio_api.api = UFFD_API;
    uffdio_api.features = 0;
    if (ioctl(uffd, UFFDIO_API, &uffdio_api) == -1)
        errExit("ioctl-UFFDIO_API");
    
    // 2. 注册userfaultfd的监控范围
    addr = sys._mmap(len, NULL);
    if (addr == MAP_FAILED)
        errExit("mmap");
    
    printf("Address returned by mmap() = %p\n", addr);

    uffdio_register.range.start = (unsigned long) addr;
    uffdio_register.range.len = len;
    uffdio_register.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(uffd, UFFDIO_REGISTER, &uffdio_register) == -1)
        errExit("ioctl-UFFDIO_REGISTER");

    // 3. 创建线程来处理PF
    s = pthread_create(&thr, NULL, fault_handler_thread, (void *)uffd);
    if (s != 0){
        errno = s;
        errExit("pthread_create");
    }

    // 4. 触发memory
    // note: 我虽然只申请了n个page，但是我能处理times个page的访问请求
    for (int i = 0; i < sys.use_list_size(); i++){
        int l;
        l = 0xf;
        while (l < sys.get_page_size()){
            udata addr = sys.get_use_list()[i];
            char c = ((char *)(addr.get_va_start()))[l];
            printf("Read address %p in main(): ", addr.get_va_start() + l);
            printf("%c\n", c);
            l += 1024;
            usleep(100000);
        }
    }

    for (int i = 0; i < sys.uzswap_list_size(); i++){
        int l;
        l = 0xf;
        while (l < sys.get_page_size()){
            udata addr = sys.get_uzswap_list()[i];
            char c = ((char *)(addr.get_va_start()))[l];
            printf("Read address %p in main(): ", addr.get_va_start() + l);
            printf("%c\n", c);
            l += 1024;
            usleep(100000);
        }
    }

    exit(EXIT_SUCCESS);
}


