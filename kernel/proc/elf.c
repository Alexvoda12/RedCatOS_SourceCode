/* elf.c — загрузчик ELF32 в адресное пространство процесса (Этап 7).
 *
 * Что он умеет (и почему именно это):
 *   · читает файл ЦЕЛИКО в кучу — SFS выдаёт файл блоками, а загрузчику
 *     нужен случайный доступ по смещениям program header'ов. Лимит ФС
 *     (268 КиБ) укладывается в арену (1 МиБ); память освобождается сразу
 *     после раскладки (SIMPLIFIED: нет mmap-подобной отложенной грузки);
 *   · для каждого PT_LOAD: берёт/находит страницу, зануляет диапазон
 *     [vaddr, vaddr+memsz) (это и есть BSS), копирует [vaddr, +filesz)
 *     из образа. Страница ищется через vmm_lookup — если два сегмента
 *     делят одну страницу (ld так делает), физкадр выделяется один раз;
 *   · собирает user-стек с рамкой argc/argv (формат входа i386 SysV).
 *
 * Ничего не «своего»: это стандартный ELF32 ET_EXEC, который линкует
 * обычный ld по user/user.ld (см. docs §11.4).
 */
#include "elf.h"
#include "task.h"          /* USER_BASE, USTACK_TOP — раскладка процесса */
#include "syscall.h"       /* коды ошибок                                */
#include "vmm.h"
#include "pmm.h"
#include "vfs.h"
#include "heap.h"
#include "kprintf.h"
#include "string.h"

/* Минимальные структуры ELF32 (SysV ABI): только то, что читаем. */
struct elf32_ehdr {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version, entry, phoff, shoff, flags;
    uint16_t ehsize, phentsize, phnum;
    uint16_t shentsize, shnum, shstrndx;
} PACKED;

struct elf32_phdr {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
} PACKED;

#define ET_EXEC 2
#define EM_386  3
#define PT_LOAD 1
#define EHSIZE  52
#define PHSIZE  32

int elf_load(const char *path, char *const argv[],
             uint32_t **pd_out, uint32_t *entry_out, uint32_t *ustack_out)
{
    /* --- 1. весь файл в кучу ------------------------------------------- */
    struct vfs_file *vf = vfs_open(path);
    if (!vf) {
        klog("elf: %s: not found", path);
        return -ENOENT;
    }
    uint32_t size = vf->inode.raw.size;
    if (size < EHSIZE) {
        klog("elf: %s: too small (%u bytes)", path, size);
        vfs_file_close(vf);
        return -EINVAL;
    }
    uint8_t *img = kmalloc(size);
    if (!img) {
        vfs_file_close(vf);
        return -ENOMEM;
    }
    int total = 0, n;
    while (total < (int)size &&
           (n = vfs_file_read(vf, img + total, size - (uint32_t)total)) > 0)
        total += n;
    vfs_file_close(vf);
    if (total != (int)size) {
        klog("elf: %s: short read %d/%u", path, total, size);
        kfree(img);
        return -EIO;
    }

    /* --- 2. валидация заголовка ---------------------------------------- */
    struct elf32_ehdr *eh = (struct elf32_ehdr *)img;
    if (eh->ident[0] != 0x7F || eh->ident[1] != 'E' ||
        eh->ident[2] != 'L'  || eh->ident[3] != 'F') {
        klog("elf: %s: bad magic", path);
        kfree(img);
        return -EINVAL;
    }
    if (eh->ident[4] != 1 || eh->ident[5] != 1) {   /* класс 32, little-endian */
        klog("elf: %s: not ELF32-le", path);
        kfree(img);
        return -EINVAL;
    }
    if (eh->type != ET_EXEC || eh->machine != EM_386) {
        klog("elf: %s: need ET_EXEC/i386 (type=%u machine=%u)",
             path, eh->type, eh->machine);
        kfree(img);
        return -EINVAL;
    }
    if (eh->phentsize < PHSIZE || eh->phnum > 32 ||
        eh->phoff + (uint32_t)eh->phnum * eh->phentsize > size) {
        klog("elf: %s: broken program headers", path);
        kfree(img);
        return -EINVAL;
    }
    uint32_t entry = eh->entry;

    /* --- 3. раскладка PT_LOAD в НОВОЕ адресное пространство ------------- */
    uint32_t *pd = vmm_create_pd();
    if (!pd) {
        kfree(img);
        return -ENOMEM;
    }

    for (int i = 0; i < eh->phnum; i++) {
        struct elf32_phdr *ph = (struct elf32_phdr *)
            (img + eh->phoff + (uint32_t)i * eh->phentsize);
        if (ph->type != PT_LOAD)
            continue;

        uint32_t seg_end = ph->vaddr + ph->memsz;
        if (ph->offset + ph->filesz > size || ph->memsz < ph->filesz ||
            ph->vaddr < USER_BASE ||
            seg_end < ph->vaddr ||                      /* переполнение */
            seg_end > USTACK_TOP - USTACK_PAGES * 4096u) { /* врезался в стек */
            klog("elf: %s: bad segment vaddr=%08x memsz=%u",
                 path, ph->vaddr, ph->memsz);
            vmm_destroy_pd(pd);
            kfree(img);
            return -EINVAL;
        }

        uint32_t start = ph->vaddr & ~4095u;
        uint32_t end   = (seg_end + 4095u) & ~4095u;
        for (uint32_t v = start; v < end; v += 4096u) {
            uint32_t pte;
            uint32_t *frame;
            if (vmm_lookup(pd, v, &pte)) {
                frame = (uint32_t *)(pte & ~0xFFFu);   /* страница общая */
            } else {
                frame = pmm_alloc_page();
                if (!frame) {
                    vmm_destroy_pd(pd);
                    kfree(img);
                    return -ENOMEM;
                }
                memset(frame, 0, 4096);
                /* SIMPLIFIED: все user-страницы RWX. W^X (запрет записи
                 * в текст) появится вместе с правами файлов на Этапе 10. */
                vmm_map(pd, v, (uintptr_t)frame,
                        VMM_PRESENT | VMM_WRITABLE | VMM_USER);
            }

            /* Пересечение сегмента с этой страницей: */
            uint32_t lo = v > ph->vaddr ? v : ph->vaddr;
            uint32_t hi = seg_end < v + 4096u ? seg_end : v + 4096u;
            uint8_t *cell = (uint8_t *)frame + (lo - v);
            uint32_t span = hi - lo;

            memset(cell, 0, span);       /* BSS и хвост переиспользованной
                                          * страницы обязаны быть нулями */
            uint32_t copy_end = ph->vaddr + ph->filesz;
            if (copy_end > lo) {
                if (copy_end > hi)
                    copy_end = hi;
                memcpy(cell, img + ph->offset + (lo - ph->vaddr),
                       copy_end - lo);
            }
        }
    }
    kfree(img);

    /* --- 4. user-стек: 16 КиБ впритык к USTACK_TOP ---------------------- */
    uint32_t stack_low = USTACK_TOP - USTACK_PAGES * 4096u;
    uint8_t *pstack = pmm_alloc_pages(USTACK_PAGES);   /* подряд → арифметика */
    if (!pstack) {
        vmm_destroy_pd(pd);
        return -ENOMEM;
    }
    memset(pstack, 0, USTACK_PAGES * 4096);
    for (uint32_t i = 0; i < USTACK_PAGES; i++)
        vmm_map(pd, stack_low + i * 4096u, (uintptr_t)(pstack + i * 4096u),
                VMM_PRESENT | VMM_WRITABLE | VMM_USER);

    /* --- 5. рамка argc/argv на вершине стека ----------------------------
     * Форма, которую ждёт любой process entry: esp → argc, argv[0..n-1],
     * NULL, envp NULL; строки — выше по стеку. Пишем в ФИЗКАДРЫ (identity),
     * а не по user-адресам: новый CR3 ещё не активирован. */
    uint8_t *phys_top = pstack + USTACK_PAGES * 4096u;
    uint8_t *top = phys_top;
    uint32_t ustr[8];
    int argc = 0;
    if (argv) {
        while (argc < 8 && argv[argc]) {
            size_t len = strlen(argv[argc]) + 1;
            if (len > 256)
                len = 256;              /* SIMPLIFIED: длинные аргументы режем */
            top -= len;
            memcpy(top, argv[argc], len);
            ustr[argc] = USTACK_TOP - (uint32_t)(phys_top - top);
            argc++;
        }
    }

    uint32_t words = 1u + (uint32_t)argc + 2u;   /* argc + argv + NULL + envp0 */
    top -= words * 4u;
    top = (uint8_t *)((uint32_t)top & ~15u);     /* SysV: esp % 16 == 0       */
    uint32_t *w = (uint32_t *)top;
    w[0] = (uint32_t)argc;
    for (int i = 0; i < argc; i++)
        w[1 + i] = ustr[i];
    w[1 + argc] = 0;                     /* конец argv  */
    w[2 + argc] = 0;                     /* пустой envp */

    *pd_out    = pd;
    *entry_out = entry;
    *ustack_out = USTACK_TOP - (uint32_t)(phys_top - top);
    return 0;
}
