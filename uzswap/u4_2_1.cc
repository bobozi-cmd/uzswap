#include <iostream>
#include <vector>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>

#include "u4_2_1.h"
using namespace std;

#ifndef DEBUG
    #define DEBUG
#endif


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
    this->max_page_elem = 3;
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

vector<udata>
uzswap::get_uzswap_list(){return this->uzswap_list;}

vector<udata>
uzswap::get_use_list(){return this->use_list;}

void 
uzswap::write_uzswap(int target)
{
    udata udata = this->use_list[target];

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
    printf("[Stub] offset is %ld, file_size is %ld, ftell=%ld\n", offset, file_size, ftell(uzswap_fd));

    // 定位文件写入位置
    if (fseek(uzswap_fd, offset, SEEK_SET) != 0)
        handle_error("write_uzswap->fseek");
    printf("[Stub]ftell=%ld\n", ftell(uzswap_fd));

    // 3. 写入内容，不够page_size的整数倍则补齐
    s = fwrite(ptr, size, n, uzswap_fd);
    if (size*n < this->page_size){
        char buf[this->page_size - size] = {' '};
        s += fwrite(buf, 1, this->page_size - size*n, uzswap_fd);
    }
    printf("[Stub]ftell=%ld, n*size=%ld\n", ftell(uzswap_fd), n*size);

    if (s != this->page_size){
        if (s == -1)
            handle_error("write");

        fprintf(stderr, "partial write\n");
        exit(EXIT_FAILURE);
    }
    fclose(uzswap_fd);

    // 4. 释放内存
#ifdef DEBUG   
    printf("[Stub] Release Memory!\n");
#endif

    if (release_memory(use_list[target].get_va_start(), use_list[target].get_va_size()) != 0)
        handle_error("release_memory");

    // 5. 调整uzswap_list 和 use_list
    this->uzswap_list.push_back(udata);
    this->use_list.erase(this->use_list.begin() + target);

#ifdef DEBUG
    printf("[Stub] Save udata in UZSWAP at offset = %ld\n", offset);
#endif

}

void
uzswap::read_back_uzswap(void* page_ptr, void (*decompression_func)(udata *))
{
    udata target_udata;
    struct uzswap_entry target_entry;
    void *ptr, *p;
    size_t offset = -1;
    int i, j;

    // 1. 定位需要读回的信息
    for(i = 0; i < uzswap_list_size(); i++)
    {
        target_udata = uzswap_list[i];
        if (target_udata.get_va_start() <= page_ptr && target_udata.get_va_start() + target_udata.get_va_size() > page_ptr)
            break;
    }
    if (target_udata.get_va_start() > page_ptr && target_udata.get_va_start() + target_udata.get_va_size() <= page_ptr)
        handle_error("read page back uzswap -> udata");

#ifdef DEBUG
    printf("[Stub] You will read back %p from page %p\n", page_ptr, target_udata.get_va_start());
#endif

    // 2. 找到该page在uzswap中的位置
    for(int j = 0; j < mapping_size(); j++)
    {
        target_entry = mapping[j];
        if (target_entry.state == UE_FREE)
            continue;
        if (target_entry.va_start == target_udata.get_va_start())
        {
            offset = target_entry.ua_start;
            mapping[j].state = UE_FREE;
            break;
        }
    }

    if (offset < 0)
        handle_error("read page back uzswap -> entry");
    
    // 3. 打开文件，并把数据映射到内存中
    int fd = open(UZSWAP, O_RDWR);
    ptr = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, offset);
        if (ptr == MAP_FAILED)
            handle_error("read back mmap");   

    if (decompression_func != NULL){
        decompression_func(&target_udata);
    }

    p = memcpy(target_udata.get_va_start(), ptr, target_udata.get_va_size());
    munmap(ptr, page_size);

    // 4. 关闭文件
    close(fd);

    // 5. 调整use_list 和 uzswap_list
    target_udata.set_ua(0);
    use_list.push_back(target_udata);
    uzswap_list.erase(uzswap_list.begin() + i);

#ifdef DEBUG
    printf("[Stub] Read back to %p content is %c\n", p, ((char *)p)[0]);
#endif

}
    
int 
uzswap::mapping_size()
{
    return this->mapping.size();
}

void 
uzswap::print_mapping()
{
    printf("UZSWAP MAPPING\n");
    printf("No\tva\t\tua\tstate\n");
    for (int i = 0; i < mapping_size(); i++)
    {
        printf("%d\t%p\t%zu\t%d\n", i, mapping[i].va_start, mapping[i].ua_start, mapping[i].state);
    }
}


void 
uzswap::print_lists()
{
    printf("USE_LIST\n");
    printf("No\tva\t\tva_size\tua_size\tcontent\n");
    for(int i = 0; i < use_list_size(); i++)
    {
        printf("%d\t%p\t%zu\t%zu\t%c\n", i, use_list[i].get_va_start(), \
            use_list[i].get_va_size(), use_list[i].get_ua_size(), ((char *)use_list[i].get_va_start())[0]);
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
uzswap::_mmap_page(size_t size, size_t (*compression_func)(udata *))
{
    void* ptr = MAP_FAILED;
    int target;
    int munmap_ret;
    udata new_udata;

    if (size > this->page_size)
        return MAP_FAILED;

    // 1. 先尝试mmap
    if (use_list_size() < this->max_page_elem)
    {
        ptr = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ptr != MAP_FAILED)
        {
#ifdef DEBUG
            printf("[Stub] mmap %zuB address=%p\n", size, ptr);
#endif
            new_udata.set_va(ptr, size);
            use_list.push_back(new_udata);
            return ptr;
        }
    }

    // 2.  选择要swap的对象在use_list中的索引
#ifdef DEBUG
    printf("[Stub] No Memory!\n");
#endif

    target = select_udata();
#ifdef DEBUG
    printf("[Stub] will release memory at %p\n", use_list[target].get_va_start());    
#endif

    // 3. 压缩并且设置 ua_size
    if (compression_func != NULL)
    {
        // compression_func() must compress memory and return compressed-size
        use_list[target].set_ua(compression_func(&use_list[target]));
    } else  {
        use_list[target].set_ua(use_list[target].get_va_size());
    }

    // 4. 写入uzswap，并释放内存，然后修改 use_list 和 uzswap_list
    write_uzswap(target);

    // 6. 重新申请内存
    ptr = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED)
    {   // memory allocated failed again
        fprintf(stderr, "mmap memory failed again\n");
        exit(EXIT_FAILURE);
    }

    // 7. 将新的udata写入use_list

#ifdef DEBUG
    printf("[Stub] OK! new memory -> %p\n", ptr);
#endif    

    new_udata.set_va(ptr, size);
    use_list.push_back(new_udata);
    return ptr;
}

void* 
uzswap::_mmap(size_t size, size_t (*compression_func)(udata *))
{
    // 向上取整
    int n = (size + page_size/2) / page_size;
    void *ptr = MAP_FAILED;

#ifdef DEBUG
    printf("[Stub] Will apply for %d pages\n", n);
#endif
    // 如果想要检测申请的虚拟内存是否和物理内存绑定，需要加一个state，（还可以把uzsap删除？）
    
    for (int i = 0; i < n; i++)
    {
        void *tmp = _mmap_page(page_size, NULL);
        
        if (tmp == MAP_FAILED)
            return MAP_FAILED;
        if (i == 0)
            ptr = tmp;
    }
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