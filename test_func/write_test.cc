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

#define TEST "test"

int 
main()
{

    FILE * fd = fopen(TEST, "r+");
    size_t file_size = ftell(fd);
    char buf[10];
    for (int i = 0; i < 10 ; i++)
        buf[i] = 'A' + i;
    
    printf("loc %ld\n", ftell(fd));
    fseek(fd, 0, SEEK_SET);
    printf("loc %ld\n", ftell(fd));

    fwrite(buf, 10, 1, fd);

    exit(EXIT_SUCCESS);
}