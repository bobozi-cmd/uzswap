#include <stdio.h>
#include <vector>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>

#include "u4_3_1.h"

#ifndef DEBUG
    #define DEBUG
#endif

uzswap::uzswap()
{
    this->_start = NULL;
    this->_len = -1;
    this->_page_nums = -1;

    this->_max_using_pages = 3;
    this->_using_pages = -1;
}

uzswap::~uzswap(){}

void *uzswap::start(){return this->_start;}
size_t uzswap::len(){return this->_len;}
int uzswap::page_nums(){return this->_page_nums;}
std::vector<udata> uzswap::va_pages(){return this->_va_pages;}
std::vector<entry> uzswap::ua_mappings(){return this->_ua_mappings;}
int uzswap::max_using_pages(){return this->_max_using_pages;}
int uzswap::using_pages(){return this->_using_pages;}

void
uzswap::print_ua_mappings()
{
    for (int i = 0; i < _ua_mappings.size(); i++)
    {
        /* code */
    }
    
}


