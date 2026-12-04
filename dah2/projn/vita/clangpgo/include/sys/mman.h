/* sys/mman.h for building LLVM's profile runtime against the vitasdk's newlib, which has none:
 * the declarations vita_profile_shims.c implements (anonymous mappings from memory blocks only). */
#ifndef DAH2_SYS_MMAN_H
#define DAH2_SYS_MMAN_H
#include <stddef.h>
#include <sys/types.h>
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON MAP_ANONYMOUS
#define MAP_FILE 0
#define MAP_FAILED ((void *)-1)
#define MADV_DONTNEED 4
void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int munmap(void *addr, size_t length);
int madvise(void *addr, size_t length, int advice);
#endif
