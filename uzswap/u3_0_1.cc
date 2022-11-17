#include <iostream>
#include <vector>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>

#include "u3.h"
using namespace std;


// ------------------------ udata
udata::udata()
{
    this->va_start = NULL;
    this->va_size = 0;
    this->ua_start = -1;
    this->ua_size = 0;
    this->state = UDATA_NEW;
}

udata::~udata()
{}

void udata::set_va(void* va_start, size_t va_size)
{
    this->va_start = va_start;
    this->va_size = va_size;
}

void udata::set_ua(long ua_start, size_t ua_size)
{
    this->ua_start = ua_start;
    this->ua_size = ua_size;
}

void udata::set_state(int state)
{
    if (state < UDATA_NEW || state > UDATA_SWAP)
        exit(EXIT_FAILURE);

    this->state = state;
}

void* udata::get_va_start(){return this->va_start;}
long udata::get_ua_start(){return this->ua_start;}
size_t udata::get_va_size(){return this->va_size;}
size_t udata::get_ua_size(){return this->ua_size;}
int udata::get_state(){return this->state;}


// ------------------------------ global variables
vector<udata> udata_list;
int page_size;
int max_used_page = 3;   // temp

// ------------------------------ temp func
void
random_write(udata * pudata);

int
check_used_page();

udata* 
select_udata();

void
print_udata_list();

void
test_munmap_region();

int
release_memory(void* start, size_t size);

void
read_back();

// -------------------------------
int main()
{

    page_size = sysconf(_SC_PAGE_SIZE);
    // init uzswap
    close(open(UZSWAP, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO));

    for (int i = 0; i < 6; i++)
    {
        size_t va_size = page_size;
        void* va_start = _malloc(1, va_size, NULL);
        if (va_start == NULL)
            exit(EXIT_FAILURE);
        
        udata tmp = udata();
        tmp.set_va(va_start, va_size);
        tmp.set_state(UDATA_NEW);
        random_write(&tmp);
        
        udata_list.push_back(tmp);
        printf("\n");
    }

    print_udata_list();

    test_munmap_region();  // use madvise, this test won't cause fault, use munmap, will cause fault.

    read_back();

    test_munmap_region();

    print_udata_list();

    exit(0);
}

// interface
void* _malloc(size_t nelem, size_t elsize, void (*compression_func)(struct udata *))
{
    void* ptr = NULL;
    udata* selected_udata;
    int munmap_ret;

    if (check_used_page() < 3)
    {
        // ptr = calloc(nelem, elsize);   // memory applied by calloc() cannot be munmap() release
        ptr = mmap(NULL, nelem*elsize, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ptr != MAP_FAILED)
        {
            printf("[Stub] mmap %zuB address=%p\n", nelem*elsize, ptr);
            return ptr;
        }
    }
    printf("[Stub] No Memory!\n");
    if (nelem * elsize > page_size)
        return NULL;

    selected_udata = select_udata();
    if (selected_udata == NULL)
        exit(EXIT_FAILURE);
    printf("[Stub] will release memory at %p\n", selected_udata->get_va_start());

    if (compression_func != NULL)
    {
        compression_func(selected_udata);
    }

    write_uzswap(selected_udata);
    
    // munmap memory
    printf("[Stub] Release Memory!\n");
    // munmap_ret = munmap(selected_udata->get_va_start(), selected_udata->get_va_size());
    // if (munmap_ret != 0)
    //     handle_error("munmap");
    if (release_memory(selected_udata->get_va_start(), selected_udata->get_va_size()) != 0)
        handle_error("release_memory");
    
    // re mmap
    ptr = mmap(NULL, nelem*elsize, PROT_READ | PROT_WRITE,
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


// ---------------------------------------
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
    pudata->set_state(UDATA_USE);
}

int
check_used_page()
{
    // check number of used page
    int num_used_page = 0;
    for(int i=0; i < udata_list.size() ; i++)
    {
        if (udata_list[i].get_state() == UDATA_SWAP)
            continue;
        num_used_page++;
    }
    printf("[Stub] There are %d using udata\n", num_used_page);
    return num_used_page;
}

udata* 
select_udata()
{
    // 找到第一个没被释放的
    int i;

    for(i = 0; i < udata_list.size(); i++)
    {
        if (udata_list[i].get_state() == UDATA_USE)
            break;
    }

    if (udata_list[i].get_state() != UDATA_USE)
        return NULL;
    return &udata_list[i];
}

void
write_uzswap(struct udata *udata)
{
    struct stat uzswap_stat;
    FILE *uzswap_fd;
    ssize_t s;
    long file_loc;
    size_t file_size;

    uzswap_fd = fopen(UZSWAP, "ab");
    if (uzswap_fd == NULL)
        handle_error("fopen");

    file_loc = ftell(uzswap_fd);
    file_size = udata->get_va_size();
    if (file_loc == -1)
        handle_error("ftell");

    s = fwrite(udata->get_va_start(), 1, udata->get_va_size(), uzswap_fd);

    if (s != udata->get_va_size()){
        if (s == -1)
            handle_error("write");

        fprintf(stderr, "partial write\n");
        exit(EXIT_FAILURE);
    }

    udata->set_ua(file_loc, file_size);
    udata->set_state(UDATA_SWAP);
    printf("[Stub] Save udata in UZSWAP at offset = %ld\n", file_loc);
    fclose(uzswap_fd);
}

void
print_udata_list()
{
    printf("No\tva\t\tva_size\tua\tua_size\tstate\n");
    for(int i = 0; i < udata_list.size(); i++)
    {
        printf("%d\t%p\t%zu\t%ld\t%zu\t%d\n", i, udata_list[i].get_va_start(), \
            udata_list[i].get_va_size(), udata_list[i].get_ua_start(), \
            udata_list[i].get_ua_size(), udata_list[i].get_state());
    }
}

void
test_munmap_region()
{
    for(int i = 0; i < udata_list.size(); i++)
    {
        // if (udata_list[i].get_state() == UDATA_SWAP)
        {
            printf("%p is %c\n", udata_list[i].get_va_start(), ((char *)udata_list[i].get_va_start())[0]);
        }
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

void
read_back()
{
    void* ptr;

    for(int i = 0; i < udata_list.size(); i++)
    {
        // 把文件里面的数据读到内存，并变成匿名页
        if (udata_list[i].get_state() == UDATA_SWAP){

            // 定位文件位置
            int fd = open(UZSWAP, O_RDWR);

            // TODO mmap()必须以PAGE_SIZE为单位进行映射，不满PAGE_SIZE的会读满PAGE_SIZE，所以如果页面被压缩过，就需要把多读的内容清空
            // 不能指定把数据读到之前的位置，因为用了madvise以后，这块虚拟地址会被一直占用
            // ptr = mmap(udata_list[i].get_va_start(), udata_list[i].get_va_size(), PROT_READ | PROT_WRITE,
            //             MAP_PRIVATE | MAP_ANONYMOUS, fd, udata_list[i].get_ua_start());
            ptr = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE, fd, udata_list[i].get_ua_start());
            
            printf("[Stub] Read back to %p content is %c\n", ptr, ((char *)ptr)[0]);

            if (ptr == MAP_FAILED)
                handle_error("read back mmap");

            void* p = memcpy(udata_list[i].get_va_start(), ptr, udata_list[i].get_ua_size());   // 从ptr读入压缩以后的size的数据，然后再解压。
            munmap(ptr, page_size);
            
            // TODO ！删除UZSWAP的内容，重新调整文件位置（麻烦）
            // 方法1：调整的时候，一起调整udata的数据；方法二，在UZSWAP里面存元数据

            // 关闭文件
            close(fd);

            // 修改udata的元数据
            udata_list[i].set_state(UDATA_USE);
            udata_list[i].set_ua(-1, 0);

            printf("[Stub] Read back to %p content is %c\n", p, ((char *)p)[0]);
        }
    }
    
}


