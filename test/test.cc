//打开文件，读取文件的内容
 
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

    // int fd_2 = open("/home/zwb/Documents/Proj_uzswap/uzswap/test/a.txt", O_RDWR);
    // char ch[1];
    // int lines = 1;

    // while (read(fd_2, ch, 1) != 0)
    // {
    //     if (ch[0] == '\n')
    //         lines += 1;
    // }
    // printf("%d lines\n", lines);

}

// 创建子函数
int fileHang(FILE *fp1)
{

    int lines = 1;
    char ch[1] = {' '};

    printf("A STUB 1\n");

    // void *p = malloc(4096);

    // ((char *)p)[0] = 'A';
    // printf("->%c\n", ((char *)p)[0]);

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

// #include <stdio.h>
// #include <stdlib.h>
 
// int main(void)
// {
//     int is_ok = EXIT_FAILURE;
//     const char* fname = "/tmp/unique_name.txt"; // or tmpnam(NULL);
//     FILE* fp = fopen(fname, "w+");
//     if(!fp) {
//         perror("File opening failed");
//         return is_ok;
//     }
//     fputs("Hello, world!\n", fp);
//     rewind(fp);
 
//     int c; // note: int, not char, required to handle EOF
//     while ((c = fgetc(fp)) != EOF) { // standard C I/O file reading loop
//        putchar(c);
//     }
 
//     if (ferror(fp)) {
//         puts("I/O error when reading");
//     } else if (feof(fp)) {
//         puts("End of file reached successfully");
//         is_ok = EXIT_SUCCESS;
//     }
 
//     fclose(fp);
//     remove(fname);
//     return is_ok;
// }