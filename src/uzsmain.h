#ifndef _UZSMAIN_H_
#define _UZSMAIN_H_

#if defined(__GLIBC__)
extern "C" void __libc_freeres();
namespace __gnu_cxx
{
  void __freeres();
}
#endif

extern "C" void __attribute__ ((constructor)) uzs_init(void);
extern "C" void __attribute__ ((destructor)) uzs_fini(void);

static void memory_summary(size_t all_mem, size_t used_mem);
static void init_uzswap_path(char *uzswap_fp, int prefix_len);

#endif