// #include <stdio.h>
// #include <stdlib.h>


// int main()
// {
    // int len = 4000 * 5;
    // char *p = (char *)malloc(len);
    // printf("malloc for %p\n", p);
    // int l = 0xf;
    // while(l < len)
    // {
    //     char c = p[l];
    //     printf("Read address %p in main(): ", p + l);
    //     printf("%c\n", c);
    //     l += 1024;
    // }



//     return 0;
// }

/*
 程序功能：分别按照字符，行标识读取文本文件

 */

// 一、按照字符读取文本文件
#include <stdio.h>
int fileHang(FILE *fp);

int main(int argc, char *argv[])
{
   
    char *f1 = argv[1];         //  后台参数
    FILE *fp1 = fopen(f1, "r"); // 创建文件指针及打开文本文件

    if (fp1 == NULL)
    {
        printf("文件 %s 打开时发生错误\n", f1);
        return -1;
    }

    fileHang(fp1); // 调用自定义函数
    fclose(fp1); // 关闭文件指针
    return 0;
}


// 创建子函数
int fileHang(FILE *fp1)
{

    int lines = 1;
    char ch;
    while ((ch = fgetc(fp1)) != EOF)// 读取到文件末尾或读取失败时返回 EOF
    { 
        
        if (ch == '\n')
        {
            lines++;
        }
        // putchar(ch);
        printf("%c", ch);
    }

    printf("\n 一共 %d 行\n",lines);
    return 1;
}

