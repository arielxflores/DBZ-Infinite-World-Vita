/* (build 205) what LLVM's profile runtime wants of <sys/mman.h>, which the VitaSDK's newlib here lacks; the
   functions are psp2-tooling's pgo/vita_profile_shims.c (anonymous mappings from memory blocks, no file ones) */
#ifndef IW_SYS_MMAN_H
#define IW_SYS_MMAN_H
#include <stddef.h>
#include <sys/types.h>
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON MAP_ANONYMOUS
#define MAP_FAILED ((void *)-1)
#define MADV_NORMAL 0
#define MADV_DONTNEED 4
#define MS_ASYNC 1
#define MS_INVALIDATE 2
#define MS_SYNC 4
void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int munmap(void *addr, size_t length);
int madvise(void *addr, size_t length, int advice);
int msync(void *addr, size_t length, int flags);
#endif
