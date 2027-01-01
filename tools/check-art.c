/* dex2oat の生成コードは syscall を発行しない。capcomp のローダーと同じ
 * デコーダで、書き換えや判定不能になる実行セグメントを事前に検出する。 */
#include "scan.h"

#include <elf.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* 0 は使用可、1 は別のコンパイル設定で再試行、2 は入力または検査の異常。 */
static int check(const unsigned char *data, size_t size, int verify)
{
    Elf64_Ehdr elf;
    if (size < sizeof elf)
        return 2;
    memcpy(&elf, data, sizeof elf);
    if (memcmp(elf.e_ident, ELFMAG, SELFMAG) || elf.e_ident[EI_CLASS] != ELFCLASS64 ||
        elf.e_machine != EM_X86_64 || elf.e_phentsize != sizeof(Elf64_Phdr) ||
        elf.e_phoff > size || elf.e_phnum > (size - elf.e_phoff) / sizeof(Elf64_Phdr))
        return 2;

    int result = 2;
    for (unsigned i = 0; i < elf.e_phnum; ++i) {
        Elf64_Phdr ph;
        memcpy(&ph, data + elf.e_phoff + i * sizeof ph, sizeof ph);
        if (ph.p_type != PT_LOAD)
            continue;
        if (ph.p_offset > size || ph.p_filesz > size - ph.p_offset)
            return 2;
        // verify の ODEX はメタデータのみ。実行可能な領域は認めない。
        if (verify && (ph.p_flags & PF_X))
            return 2;
        if (!ph.p_filesz)
            continue;
        if (!(ph.p_flags & PF_X)) {
            if (verify && (ph.p_flags & PF_R))
                result = 0;
            continue;
        }
        struct capcomp_scan_stats stats;
        if (capcomp_scan(data + ph.p_offset, ph.p_filesz, NULL, NULL, &stats))
            return 2;
        if (stats.covered != stats.candidates)
            return 1;
        result = 0;
    }
    return result;
}

int main(int argc, char **argv)
{
    int verify = argc == 3 && !strcmp(argv[1], "--verify");
    if (!verify && argc != 2)
        return 2;
    int fd = open(argv[argc - 1], O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_size <= 0)
        return 2;
    void *data = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (data == MAP_FAILED)
        return 2;
    int result = check(data, st.st_size, verify);
    munmap(data, st.st_size);
    return result;
}
