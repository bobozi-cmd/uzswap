#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <lz4.h>
#include <lzo/lzo1x.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <zlib.h>

#include "filepage.h"
#include "uzspage.h"
#include "uzsentry.h"
#include "uzspagetable.h"
#include "uzsfilepagetable.h"
#include "uzsmalloc.h"
#include "uzsmain.h"

#define handle_error(msg) \
    do { fprintf(stderr, msg); fprintf(stderr, "\n"); exit(EXIT_FAILURE); } while (0)


#if defined(__linux__)
/* ----------- Linux Wrapper Functions --------------------------- */
/* Extern declarations of glibc actual heap functions */
extern "C" void *__libc_malloc(size_t size);
extern "C" void __libc_free(void* ptr);
extern "C" void *__libc_calloc(size_t nmemb, size_t size);
extern "C" void *__libc_realloc(void* ptr, size_t size);

#else
    #warning "Unsupported platform"
#endif