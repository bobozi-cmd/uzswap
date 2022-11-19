#include <iostream>
#include <vector>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>

#include "u3_1.h"
using namespace std;


// ------------------------ udata
udata::udata()
{
    this->va_start = NULL;
    this->va_size = 0;
    this->ua_size = 0;
}

udata::~udata()
{}

void udata::set_va(void* va_start, size_t va_size)
{
    this->va_start = va_start;
    this->va_size = va_size;
}

void udata::set_ua(size_t ua_size)
{
    this->ua_size = ua_size;
}

void* udata::get_va_start(){return this->va_start;}
size_t udata::get_va_size(){return this->va_size;}
size_t udata::get_ua_size(){return this->ua_size;}

vector<udata> uzswap_list, use_list;
int page_size;
int max_used_page = 3;   // temp

// ------------------------------ temp func
void
random_write(udata * pudata);

void
test_munmap_region();

int
check_uzswap_list();

void
test_read_back_uzswap(void (*decompression_func)(struct udata *));

// -------------------------------
int main()
{

    page_size = sysconf(_SC_PAGE_SIZE);
    // init uzswap
    close(open(UZSWAP, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO));

    for (int i = 0; i < 6; i++)
    {
        size_t va_size = page_size;
        void* va_start = _mmap(va_size, NULL);
        if (va_start == NULL)
            exit(EXIT_FAILURE);
        
        udata tmp = udata();
        tmp.set_va(va_start, va_size);
        random_write(&tmp);
        
        use_list.push_back(tmp);
        printf("\n");
    }

    print_udata_list();

    // test_munmap_region();  // use madvise, this test won't cause fault, use munmap, will cause fault.

    test_read_back_uzswap(NULL);

    // test_munmap_region();

    print_udata_list();
    
    exit(0);
}

// interface
void* _mmap(size_t size, void (*compression_func)(struct udata *))
{
    void* ptr = NULL;
    udata selected_udata;
    int munmap_ret;

    if (check_use_list() < 3)
    {
        // ptr = calloc(nelem, elsize);   // memory applied by calloc() cannot be munmap() release
        ptr = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ptr != MAP_FAILED)
        {
            printf("[Stub] mmap %zuB address=%p\n", size, ptr);
            return ptr;
        }
    }
    printf("[Stub] No Memory!\n");
    if (size > page_size)
        return NULL;

    selected_udata = select_udata();
    printf("[Stub] will release memory at %p\n", selected_udata.get_va_start());

    if (compression_func != NULL)
    {
        compression_func(&selected_udata);
    }
    // TODO 压缩这一步应该就写入ua_size了
    write_uzswap(selected_udata);
    
    // munmap memory
    printf("[Stub] Release Memory!\n");
    // munmap_ret = munmap(selected_udata->get_va_start(), selected_udata->get_va_size());
    // if (munmap_ret != 0)
    //     handle_error("munmap");
    if (release_memory(selected_udata.get_va_start(), selected_udata.get_va_size()) != 0)
        handle_error("release_memory");
    
    // re mmap
    ptr = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED)
    {   // memory allocated failed again
        fprintf(stderr, "mmap memory failed again\n");
        exit(EXIT_FAILURE);
    }

    // other operations
    printf("[Stub] OK! new memory -> %p\n", ptr);

    return ptr;
}

void
random_write(udata * pudata)
{
    if (pudata == NULL || pudata->get_va_start() == NULL)
        exit(EXIT_FAILURE);
    
    // memset函数按字节对内存块进行初始化，
    // 所以不能用它将int数组初始化为0和-1之外的其他值（除非该值高字节和低字节相同）。
    char n;
    n = 'A' + rand()%10;

    printf("[Stub] set memory %p as %c\n", pudata->get_va_start(), n);
    memset(pudata->get_va_start(), n, pudata->get_va_size());
}

int 
check_use_list()
{
    return use_list.size();
}

int
check_uzswap_list()
{
    return uzswap_list.size();
}

udata
select_udata()
{
    // 选择第一个没被释放的
    if (check_use_list() < 1)
        handle_error("select udata");

    udata ret = use_list[0];
    // delete elem from use_list
    use_list.erase(use_list.begin());  // TODO 应该将删除的逻辑放在哪一步？
    
    printf("[Stub] select udata at %p\n", ret.get_va_start());
    return ret;
}

void
write_uzswap(struct udata udata)
{
    struct stat uzswap_stat;
    FILE *uzswap_fd;
    ssize_t s;
    long file_loc;
    size_t file_size;

    uzswap_fd = fopen(UZSWAP, "a");  //  在 UNIX/Linux 平台中，用文本方式或二进制方式打开文件没有任何区别。
    if (uzswap_fd == NULL)
        handle_error("fopen");

    file_loc = ftell(uzswap_fd);
    file_size = udata.get_va_size();
    if (file_loc == -1)
        handle_error("ftell");

    s = fwrite(udata.get_va_start(), 1, udata.get_va_size(), uzswap_fd);

    if (s != udata.get_va_size()){
        if (s == -1)
            handle_error("write");

        fprintf(stderr, "partial write\n");
        exit(EXIT_FAILURE);
    }

    udata.set_ua(file_size);
    uzswap_list.push_back(udata);

    printf("[Stub] Save udata in UZSWAP at offset = %ld\n", file_loc);
    fclose(uzswap_fd);
}

void
print_udata_list()
{
    printf("USE_LIST\n");
    printf("No\tva\t\tva_size\tua_size\n");
    for(int i = 0; i < check_use_list(); i++)
    {
        printf("%d\t%p\t%zu\t%zu\n", i, use_list[i].get_va_start(), \
            use_list[i].get_va_size(), use_list[i].get_ua_size());
    }

    printf("UZSWAP_LIST\n");
    printf("No\tva\t\tva_size\tua_size\n");
    for(int i = 0; i < check_uzswap_list(); i++)
    {
        printf("%d\t%p\t%zu\t%zu\n", i, uzswap_list[i].get_va_start(), \
            uzswap_list[i].get_va_size(), uzswap_list[i].get_ua_size());
    }
}

void
test_munmap_region()
{
    for(int i = 0; i < check_uzswap_list(); i++)
    {
        printf("%p is %c\n", uzswap_list[i].get_va_start(), ((char *)uzswap_list[i].get_va_start())[0]);
    }
}

int
release_memory(void* start, size_t size)
{   // return 0 if successfully release,  else failed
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

// --------------- test version
// void
// read_back_uzswap(void (*compression_func)(struct udata *))
// {
//     void *ptr, *p;
//     size_t offset = 0;
//     struct udata curdata;
//     int len = check_uzswap_list();

//     for(int i = 0; i < len; i++)
//     {
//         curdata = uzswap_list[i];
//         // 把文件里面的数据读到内存，并变成匿名页
//         // 定位文件位置
//         int fd = open(UZSWAP, O_RDWR);

//         // mmap()必须以PAGE_SIZE为单位进行映射，不满PAGE_SIZE的会读满PAGE_SIZE，所以如果页面被压缩过，就需要把多读的内容清空
//         // 不能指定把数据读到之前的位置，因为用了madvise以后，这块虚拟地址会被一直占用
//         ptr = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, offset);
//         if (ptr == MAP_FAILED)
//             handle_error("read back mmap");

//         // TODO 这里可以改成直接把解压过的数据填充到这里
//         p = memcpy(curdata.get_va_start(), ptr, curdata.get_ua_size());   // 从ptr读入压缩以后的size的数据，然后再解压。
//         munmap(ptr, page_size);
        
//         // TODO ！删除UZSWAP的内容，重新调整文件位置（麻烦）
//         // 方法1：调整的时候，一起调整udata的数据 O(n*n)；方法二，在UZSWAP里面存元数据 O(n)

//         // 关闭文件
//         close(fd);

//         // 修改offset
//         offset = curdata.get_ua_size();

//         // 修改udata的元数据
//         curdata.set_ua(0);
//         uzswap_list.erase(uzswap_list.begin()+i);
//         use_list.push_back(curdata);

//         printf("[Stub] Read back to %p content is %c\n", p, ((char *)p)[0]);
//     }
    
// }


void
read_page_back_uzswap(void* page_ptr, void (*decompression_func)(struct udata *))
{
    struct udata target_udata;
    void *ptr, *p;
    size_t offset = 0;
    int i;

    // locate target uzswapped memory
    for(i = 0; i < check_uzswap_list(); i++)
    {
        target_udata = uzswap_list[i];
        if (target_udata.get_va_start() <= page_ptr && target_udata.get_va_start() + target_udata.get_va_size() > page_ptr)
            break;
        offset += target_udata.get_ua_size();
    }
    if (target_udata.get_va_start() > page_ptr && target_udata.get_va_start() + target_udata.get_va_size() <= page_ptr)
        handle_error("read page back uzswap");

    printf("[Stub] You will read back %p from page %p\n", page_ptr, target_udata.get_va_start());

    int fd = open(UZSWAP, O_RDWR);
    ptr = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, offset);
        if (ptr == MAP_FAILED)
            handle_error("read back mmap");
    
    // TODO 这里可以改成直接把解压过的数据填充到这里
    p = memcpy(target_udata.get_va_start(), ptr, target_udata.get_ua_size());   // 从ptr读入压缩以后的size的数据，然后再解压。
    munmap(ptr, page_size);

    // 关闭文件
    close(fd);

    // 删除UZSWAP的内容(offset~offset+target_udata.get_ua_size())，重新调整文件位置
    delete_uzswap(offset, target_udata.get_ua_size());

    // 修改udata的元数据
    target_udata.set_ua(0);
    uzswap_list.erase(uzswap_list.begin()+i);
    use_list.push_back(target_udata);

    printf("[Stub] Read back to %p content is %c\n", p, ((char *)p)[0]);

}

void
test_read_back_uzswap(void (*decompression_func)(struct udata *))
{
    read_page_back_uzswap(uzswap_list[0].get_va_start() + 0xf, decompression_func);
    read_page_back_uzswap(uzswap_list[0].get_va_start() + 0xf, decompression_func);
}

void
delete_uzswap(ssize_t offset, ssize_t size)
{
    // will use extra memory...
    FILE *fin, *ftp;
    char a[1];
    ssize_t cursor = 0;

    fin = fopen(UZSWAP, "r");
    ftp = fopen("tmp", "w");
    if (fin == NULL || ftp == NULL)
        handle_error("delete uzswap");

    while (fread(a, 1, 1, fin) == 1){
        // 将不在范围里面的数据存到临时文件中
        if (offset > cursor || offset + size <= cursor)
            fwrite(a, 1, 1, ftp);
        cursor++;
    }
    
    fclose(fin);
    fclose(ftp);
    
    remove(UZSWAP);
    rename("tmp", UZSWAP);
}

