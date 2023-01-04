#include <stdio.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <unistd.h>

static char filename[] = "b.txt"; 

int main()
{
    int fd = open(filename, O_RDWR);
    if (fd == -1)
        exit(EXIT_FAILURE);
    
    char content[] = "0123456789";
    // 写入10个字节内容
    write(fd, content, sizeof(content)-1);

    close(fd);

    // 在文件中某个位置覆盖内容
    int fd2 = open(filename, O_RDWR);
    if (fd2 == -1)
        exit(EXIT_FAILURE);

    off_t offset = 4;
    
    lseek(fd2, offset, SEEK_SET);
    char content2[] = "5555";
    write(fd2, content2, sizeof(content2)-1);
    close(fd2);

}
