#include <zlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <string.h>
#include <assert.h>
#include <fcntl.h>

using namespace std;


int
main()
{
    unsigned long pagesize = 4096;
    unsigned long pagesize_dst;
    unsigned long pagesize_dedst;

    void *src = mmap(NULL, pagesize, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(src, 'b', pagesize);
    unsigned char dst[pagesize], dedst[pagesize];

    // 压缩
    // int have = compress_memory(src, dst, pagesize);
    compress(dst, &pagesize_dst, (unsigned char *)src, pagesize);
    printf("After compressed len: %ld\n", pagesize_dst);

    int fdout = open("memtest", O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (write(fdout, dst, pagesize_dst) != pagesize_dst) {
        exit(EXIT_FAILURE);
    }

    // 解压缩
    uncompress(dedst, &pagesize_dedst, dst, pagesize_dst);
    printf("After uncompressed len: %ld\n", pagesize_dedst);
    printf("%c\n", dedst[0]);

    exit(EXIT_SUCCESS);
}
