#include <iostream>
#include <vector>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>

#include "u3_2_1.h"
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

void 
udata::set_va(void* va_start, size_t va_size)
{
    this->va_start = va_start;
    this->va_size = va_size;
}

void 
udata::set_ua(size_t ua_size)
{
    this->ua_size = ua_size;
}

void* udata::get_va_start(){return this->va_start;}
size_t udata::get_va_size(){return this->va_size;}
size_t udata::get_ua_size(){return this->ua_size;}

// ------------------------ uzswap
uzswap::uzswap()
{
    // init uzswap
    close(open(UZSWAP, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO));

    this->page_size = sysconf(_SC_PAGE_SIZE);
    this->uzswap_cache = malloc(this->page_size);
}

uzswap::~uzswap()
{}

void 
uzswap::set_page_size(int page_size)
{
    this->page_size = page_size;
}

int 
uzswap::get_page_size(){return this->page_size;}

void 
uzswap::write_uzswap(int target)
{
    struct udata udata = this->use_list[target];

    //write info
    void *ptr = udata.get_va_start();
    size_t n = udata.get_ua_size(), size = 1;
    FILE *uzswap_fd;

    struct stat uzswap_stat;
    size_t s;
    long offset = -1;
    size_t file_size;
    int i;

    // 1.打开UZSWAP，并且检查文件状态
    uzswap_fd = fopen(UZSWAP, "a");  //  在 UNIX/Linux 平台中，用文本方式或二进制方式打开文件没有任何区别。
    if (uzswap_fd == NULL)
        handle_error("fopen");

    file_size = ftell(uzswap_fd);
    if (file_size == -1)
        handle_error("ftell");

    // 2.在mapping里面找到可以使用的block 或者 使用新开辟的空间
    for(i = 0; i < mapping_size(); i++){
        if (this->mapping[i].state == UE_FREE){
            offset = i * page_size;
            break;
        }
    }

    if (offset < 0){
        // 需要开辟新的空间了
        offset = file_size;
        struct uzswap_entry new_region = {
            .va_start = ptr,
            .ua_start = offset,
            .state = UE_USE
        };
        this->mapping.push_back(new_region);
    }else{
        // 直接修改已存在的entry
        mapping[i].va_start = ptr;
        mapping[i].ua_start = offset;
        mapping[i].state = UE_USE;
    }

    // 定位文件写入位置
    if (fseek(uzswap_fd, offset, SEEK_SET) != 0)
        handle_error("write_uzswap->fseek");

    // 3. 写入内容，不够page_size的整数倍则补齐
    s = fwrite(ptr, size, n, uzswap_fd);
    if (size*n < this->page_size){
        char buf[this->page_size - size] = {' '};
        s += fwrite(buf, 1, this->page_size - size*n, uzswap_fd);
    }
    if (s != this->page_size){
        if (s == -1)
            handle_error("write");

        fprintf(stderr, "partial write\n");
        exit(EXIT_FAILURE);
    }
    fclose(uzswap_fd);

    // 4. 调整uzswap_list 和 use_list
    this->uzswap_list.push_back(udata);
    this->use_list.erase(this->use_list.begin() + target);

    printf("[Stub] Save udata in UZSWAP at offset = %ld\n", offset);
}

void
uzswap::read_back_uzswap(void* page_ptr, void (*decompression_func)(struct udata *))
{

}
    
int 
uzswap::mapping_size()
{
    return this->mapping.size();
}


void 
uzswap::print_lists()
{
    printf("USE_LIST\n");
    printf("No\tva\t\tva_size\tua_size\n");
    for(int i = 0; i < use_list_size(); i++)
    {
        printf("%d\t%p\t%zu\t%zu\n", i, use_list[i].get_va_start(), \
            use_list[i].get_va_size(), use_list[i].get_ua_size());
    }

    printf("UZSWAP_LIST\n");
    printf("No\tva\t\tva_size\tua_size\n");
    for(int i = 0; i < uzswap_list_size(); i++)
    {
        printf("%d\t%p\t%zu\t%zu\n", i, uzswap_list[i].get_va_start(), \
            uzswap_list[i].get_va_size(), uzswap_list[i].get_ua_size());
    }    
}

int
uzswap::use_list_size()
{
    return this->use_list.size();
}

int
uzswap::uzswap_list_size()
{
    return this->uzswap_list.size();
}

int 
uzswap::select_udata()
{
    if (use_list_size() < 1)
        handle_error("select udata");
    
    return 0;
}


// -------------------------------- _mmap

void* 
uzswap::_mmap(size_t size, size_t (*compression_func)(struct udata *))
{
    void* ptr = NULL;
    int target;
    int munmap_ret;
    udata new_udata;

    // 1. 先尝试mmap
    if (use_list_size() < 3)
    {
        ptr = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ptr != MAP_FAILED)
        {
            printf("[Stub] mmap %zuB address=%p\n", size, ptr);

            new_udata.set_va(ptr, size);
            use_list.push_back(new_udata);
            return ptr;
        }
    }

    // 2.  选择要swap的对象在use_list中的索引
    printf("[Stub] No Memory!\n");
    if (size > page_size)
        return NULL;

    target = select_udata();
    printf("[Stub] will release memory at %p\n", use_list[target].get_va_start());    

    // 3. 压缩并且设置 ua_size
    if (compression_func != NULL)
    {
        // compression_func() must compress memory and return compressed-size
        use_list[target].set_ua(compression_func(&use_list[target]));
    } else  {
        use_list[target].set_ua(use_list[target].get_va_size());
    }

    // 4. 写入uzswap，并修改 use_list 和 uzswap_list
    write_uzswap(target);

    // 5. 释放物理内存
    printf("[Stub] Release Memory!\n");
    if (release_memory(use_list[target].get_va_start(), use_list[target].get_va_size()) != 0)
        handle_error("release_memory");

    // 6. 重新申请内存
    ptr = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED)
    {   // memory allocated failed again
        fprintf(stderr, "mmap memory failed again\n");
        exit(EXIT_FAILURE);
    }

    // 7. 将新的udata写入use_list

    printf("[Stub] OK! new memory -> %p\n", ptr);
    
    new_udata.set_va(ptr, size);
    use_list.push_back(new_udata);
    return ptr;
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