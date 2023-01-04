//  打开文件，读取文件的内容
//  gdb -q ./test/test -d ~/Documents/glibc-2.31/libio/
 
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
 
int fileHang(FILE *fp);

int main()
{
    FILE *fd = fopen("/home/zwb/Documents/Proj_uzswap/uzswap/test/a.txt", "rw+");
    if (fd == NULL)
    {
        printf("文件打开时发生错误\n");
        return -1;
    }

    fileHang(fd);

    fclose(fd);
}

// 创建子函数
int fileHang(FILE *fp1)
{

    int lines = 1;
    char ch[1] = {' '};

    printf("A STUB 1\n");

    while (fread(ch, sizeof(char), 1, fp1) != 0)// 读取到文件末尾或读取失败时返回 EOF
    { 
        
        if (((char *) ch)[0] == '\n')
        {
            lines++;
        }
    }

    printf("A STUB 2\n");
    
    int ert = ferror(fp1);
    printf("ert=%d\n", ert);
    if(ert){
        puts("读取出错");
    }else{
        puts("读取成功");
    }

    printf("一共 %d 行\n", lines);
    return 1;
}
