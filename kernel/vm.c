#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

extern char etext[];  // kernel.ld sets this to end of kernel code.

extern char trampoline[]; // trampoline.S

// Make a direct-map page table for the kernel.
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t) kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // uart registers
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio disk interface
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

#ifdef LAB_NET
  // PCI-E ECAM (configuration space), for pci.c
  kvmmap(kpgtbl, 0x30000000L, 0x30000000L, 0x10000000, PTE_R | PTE_W);

  // pci.c maps the e1000's registers here.
  kvmmap(kpgtbl, 0x40000000L, 0x40000000L, 0x20000, PTE_R | PTE_W);
#endif  

  // PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // map kernel text executable and read-only.
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext-KERNBASE, PTE_R | PTE_X);

  // map kernel data and the physical RAM we'll make use of.
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP-(uint64)etext, PTE_R | PTE_W);

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // allocate and map a kernel stack for each process.
  proc_mapstacks(kpgtbl);
  
  return kpgtbl;
}

// Initialize the kernel_pagetable, shared by all CPUs.
void
kvminit(void)
{
  kernel_pagetable = kvmmake();
}

// Switch the current CPU's h/w page table register to
// the kernel's page table, and enable paging.
void
kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // flush stale entries from the TLB.
  sfence_vma();
}

// Return the address of the PTE in page table pagetable
// that corresponds to virtual address va.  If alloc!=0,
// create any required page-table pages.
//
// The risc-v Sv39 scheme has three levels of page-table
// pages. A page-table page contains 512 64-bit PTEs.
// A 64-bit virtual address is split into five fields:
//   39..63 -- must be zero.
//   30..38 -- 9 bits of level-2 index.
//   21..29 -- 9 bits of level-1 index.
//   12..20 -- 9 bits of level-0 index.
//    0..11 -- 12 bits of byte offset within the page.

static int
pte_is_leaf(pte_t pte)
{
  return (pte & (PTE_R | PTE_W | PTE_X)) != 0;
}

static pte_t *
walk_with_level(pagetable_t pagetable, uint64 va,
                int alloc, int *level_out)
{
  if(va >= MAXVA)
    panic("walk");

  for(int level = 2; level > 0; level--){
    pte_t *pte = &pagetable[PX(level, va)];

    if(*pte & PTE_V){
      // A level-1 leaf represents a 2-MiB superpage.
      if(pte_is_leaf(*pte)){
        if(level_out)
          *level_out = level;
        return pte;
      }

      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if(!alloc)
        return 0;

      pagetable_t newpt = (pagetable_t)kalloc();
      if(newpt == 0)
        return 0;

      memset(newpt, 0, PGSIZE);
      *pte = PA2PTE(newpt) | PTE_V;
      pagetable = newpt;
    }
  }

  if(level_out)
    *level_out = 0;

  return &pagetable[PX(0, va)];
}

pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  return walk_with_level(pagetable, va, alloc, 0);
}

// Look up a virtual address, return the physical address,
// or 0 if not mapped.
// Can only be used to look up user pages.
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;
  int level;

  if(va >= MAXVA)
    return 0;

  pte = walk_with_level(pagetable, va, 0, &level);
  if(pte == 0)
    return 0;

  if((*pte & PTE_V) == 0)
    return 0;

  if((*pte & PTE_U) == 0)
    return 0;

  pa = PTE2PA(*pte);

  if(level == 1){
    /*
     * walkaddr normally returns the physical base of the
     * corresponding 4-KiB subpage. Add the offset of that
     * 4-KiB page inside the 2-MiB superpage.
     */
    pa += PGROUNDDOWN(va) & (SUPERPGSIZE - 1);
  } else if(level != 0){
    return 0;
  }

  return pa;
}


#if defined(LAB_PGTBL) || defined(SOL_MMAP) || defined(SOL_COW)

static void
vmprint_walk(pagetable_t pagetable, uint64 va, int level)
{
  for(int i = 0; i < 512; i++){

    pte_t pte = pagetable[i];

    if((pte & PTE_V) == 0)
      continue;


    uint64 pteva = va | ((uint64)i << PXSHIFT(2 - level));

    for(int j = 0; j <= level; j++)
      printf(" ..");


    uint64 pa = PTE2PA(pte);


    printf("%p: pte %p pa %p\n",
           (void *)pteva,
           (void *)pte,
           (void *)pa);


    /*
     * 如果不是叶子PTE，说明它指向下一级页表
     */
    if(!pte_is_leaf(pte)){
      vmprint_walk((pagetable_t)pa, pteva, level + 1);
    }
  }
}

void
vmprint(pagetable_t pagetable)
{
  printf("page table %p\n", pagetable);

  vmprint_walk(pagetable, 0, 0);
}
#endif



// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if(mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa.
// va and size MUST be page-aligned.
// Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.

static pte_t *
walk_to_level(pagetable_t pagetable, uint64 va,
              int alloc, int target_level)
{
  if(va >= MAXVA)
    panic("walk_to_level");

  for(int level = 2; level > target_level; level--){
    pte_t *pte = &pagetable[PX(level, va)];

    if(*pte & PTE_V){
      // An existing leaf conflicts with creating a lower mapping.
      if(pte_is_leaf(*pte))
        return 0;

      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if(!alloc)
        return 0;

      pagetable_t newpt = (pagetable_t)kalloc();
      if(newpt == 0)
        return 0;

      memset(newpt, 0, PGSIZE);
      *pte = PA2PTE(newpt) | PTE_V;
      pagetable = newpt;
    }
  }

  return &pagetable[PX(target_level, va)];
}

static int
supermappage(pagetable_t pagetable,
             uint64 va, uint64 pa, int perm)
{
  if((va % SUPERPGSIZE) != 0)
    panic("supermappage: va");

  if((pa % SUPERPGSIZE) != 0)
    panic("supermappage: pa");

  // Stop at level 1 instead of level 0.
  pte_t *pte = walk_to_level(pagetable, va, 1, 1);
  if(pte == 0)
    return -1;

  if(*pte & PTE_V)
    panic("supermappage: remap");

  *pte = PA2PTE(pa) | perm | PTE_V;
  return 0;
}

int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  uint64 a, last;
  pte_t *pte;

  if((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if(size == 0)
    panic("mappages: size");
  
  a = va;
  last = va + size - PGSIZE;
  for(;;){
    if((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if(*pte & PTE_V)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if(a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t) kalloc();
  if(pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

static int
demote_superpage(pagetable_t pagetable, uint64 va)
{
  uint64 baseva = SUPERPGROUNDDOWN(va);
  int level;

  pte_t *superpte =
    walk_with_level(pagetable, baseva, 0, &level);

  if(superpte == 0 ||
     (*superpte & PTE_V) == 0 ||
     level != 1 ||
     !pte_is_leaf(*superpte))
    return -1;

  uint64 oldpa = PTE2PA(*superpte);
  uint flags = PTE_FLAGS(*superpte) & ~PTE_V;

  // Allocate a new level-0 page-table page.
  pagetable_t lower = (pagetable_t)kalloc();
  if(lower == 0)
    return -1;

  memset(lower, 0, PGSIZE);

  int i;

  for(i = 0; i < 512; i++){
    char *mem = kalloc();

    if(mem == 0)
      goto err;

    memmove(mem,
            (void *)(oldpa + (uint64)i * PGSIZE),
            PGSIZE);

    lower[i] =
      PA2PTE((uint64)mem) | flags | PTE_V;
  }

  /*
   * Replace the level-1 leaf PTE with a pointer
   * to the newly created level-0 page table.
   */
  *superpte = PA2PTE((uint64)lower) | PTE_V;

  // Discard any cached superpage translation.
  sfence_vma();

  // The original 2-MiB physical area is no longer mapped.
  superfree((void *)oldpa);

  return 0;

err:
  for(int j = 0; j < i; j++){
    if(lower[j] & PTE_V)
      kfree((void *)PTE2PA(lower[j]));
  }

  kfree((void *)lower);
  return -1;
}

// Remove npages of mappings starting from va. va must be
// page-aligned. It's OK if the mappings don't exist.
// Optionally free the physical memory.
void
uvmunmap(pagetable_t pagetable, uint64 va,
         uint64 npages, int do_free)
{
  uint64 a;
  uint64 end;
  pte_t *pte;
  int level;

  if((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  a = va;
  end = va + npages * PGSIZE;

  while(a < end){
    pte = walk_with_level(pagetable, a, 0, &level);

    // A process may contain unmapped holes (for example after a
    // partial allocation failure).  uvmunmap() explicitly permits
    // such holes, so move on to the next ordinary page.
    if(pte == 0 || (*pte & PTE_V) == 0){
      a += PGSIZE;
      continue;
    }

    if(!pte_is_leaf(*pte))
      panic("uvmunmap: not leaf");

    if(level == 1){
      uint64 base = SUPERPGROUNDDOWN(a);

      /*
       * The unmap range covers the whole superpage,
       * so release it directly.
       */
      if(a == base && end - a >= SUPERPGSIZE){
        if(do_free)
          superfree((void *)PTE2PA(*pte));

        *pte = 0;
        a += SUPERPGSIZE;
        continue;
      }

      /*
       * Only part of this superpage is being removed.
       * Convert it to ordinary pages first.
       */
      if(demote_superpage(pagetable, a) < 0)
        panic("uvmunmap: demote");

      /*
       * Do not advance a yet. Re-process the same address;
       * it is now represented by a level-0 PTE.
       */
      continue;
    }

    if(level != 0)
      panic("uvmunmap: unsupported level");

    if(do_free)
      kfree((void *)PTE2PA(*pte));

    *pte = 0;
    a += PGSIZE;
  }

  sfence_vma();
}


// Allocate PTEs and physical memory to grow process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz,
         uint64 newsz, int xperm)
{
  char *mem;
  uint64 a;

  if(newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);
  a = oldsz;

  while(a < newsz){
    /*
     * Use a superpage only if:
     * 1. the virtual address is 2-MiB aligned;
     * 2. at least 2 MiB remains.
     */
    if((a % SUPERPGSIZE) == 0 &&
       newsz - a >= SUPERPGSIZE){

      mem = (char *)superalloc();

      /*
       * If no superpage is available, fall back to
       * ordinary 4-KiB pages.
       */
      if(mem != 0){
        memset(mem, 0, SUPERPGSIZE);

        if(supermappage(pagetable, a, (uint64)mem,
                        PTE_R | PTE_U | xperm) < 0){
          superfree(mem);
          goto err;
        }

        a += SUPERPGSIZE;
        continue;
      }
    }

    // Allocate a normal 4-KiB page.
    mem = kalloc();
    if(mem == 0)
      goto err;

    memset(mem, 0, PGSIZE);

    if(mappages(pagetable, a, PGSIZE,
                (uint64)mem,
                PTE_R | PTE_U | xperm) != 0){
      kfree(mem);
      goto err;
    }

    a += PGSIZE;
  }

  return newsz;

err:
  uvmdealloc(pagetable, a, oldsz);
  return 0;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if(newsz >= oldsz)
    return oldsz;

  if(PGROUNDUP(newsz) < PGROUNDUP(oldsz)){
    int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  // there are 2^9 = 512 PTEs in a page table.
  for(int i = 0; i < 512; i++){
    pte_t pte = pagetable[i];
    if((pte & PTE_V) && (pte & (PTE_R|PTE_W|PTE_X)) == 0){
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if(pte & PTE_V){
      // backtrace();
      panic("freewalk: leaf");
    }
  }
  kfree((void*)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if(sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz)/PGSIZE, 1);
  freewalk(pagetable);
}

// Given a parent process's page table, copy
// its memory into a child's page table.
// Copies both the page table and the
// physical memory.
// returns 0 on success, -1 on failure.
// frees any allocated pages on failure.
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa;
  uint64 i = 0;
  uint flags;
  char *mem;
  int level;

  while(i < sz){
    pte = walk_with_level(old, i, 0, &level);

    // Preserve holes left by lazy allocation.  The child will fault
    // and allocate its own page if it later accesses such an address.
    if(pte == 0 || (*pte & PTE_V) == 0){
      i += PGSIZE;
      continue;
    }

    if(!pte_is_leaf(*pte))
      panic("uvmcopy: not leaf");

    pa = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte) & ~PTE_V;

    if(level == 1){
      if((i % SUPERPGSIZE) != 0)
        panic("uvmcopy: unaligned superpage");

      mem = (char *)superalloc();
      if(mem == 0)
        goto err;

      memmove(mem, (void *)pa, SUPERPGSIZE);

      if(supermappage(new, i,
                      (uint64)mem, flags) < 0){
        superfree(mem);
        goto err;
      }

      i += SUPERPGSIZE;
    } else if(level == 0){
      mem = kalloc();
      if(mem == 0)
        goto err;

      memmove(mem, (void *)pa, PGSIZE);

      if(mappages(new, i, PGSIZE,
                  (uint64)mem, flags) != 0){
        kfree(mem);
        goto err;
      }

      i += PGSIZE;
    } else {
      panic("uvmcopy: unsupported level");
    }
  }

  return 0;

err:
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  
  pte = walk(pagetable, va, 0);
  if(pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
int
copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  while(len > 0){
    va0 = PGROUNDDOWN(dstva);
    if (va0 >= MAXVA)
      return -1;

    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0) {
      if((pa0 = vmfault(pagetable, va0, 0)) == 0) {
        return -1;
      }
    }

    if((pte = walk(pagetable, va0, 0)) == 0) {
      // printf("copyout: pte should exist %lx %ld\n", dstva, len);
      return -1;
    }


    // forbid copyout over read-only user text pages.
    if((*pte & PTE_W) == 0)
      return -1;
    
    n = PGSIZE - (dstva - va0);
    if(n > len)
      n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int
copyin(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;
  
  while(len > 0){
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0) {
      if((pa0 = vmfault(pagetable, va0, 0)) == 0) {
        return -1;
      }
    }
    n = PGSIZE - (srcva - va0);
    if(n > len)
      n = len;
    memmove(dst, (void *)(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int
copyinstr(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;

  while(got_null == 0 && max > 0){
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0)
      return -1;
    n = PGSIZE - (srcva - va0);
    if(n > max)
      n = max;

    char *p = (char *) (pa0 + (srcva - va0));
    while(n > 0){
      if(*p == '\0'){
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
  }
  if(got_null){
    return 0;
  } else {
    return -1;
  }
}




// allocate and map user memory if process is referencing a page
// that was lazily allocated in sys_sbrk().
// returns 0 if va is invalid or already mapped, or if
// out of physical memory, and physical address if successful.
uint64
vmfault(pagetable_t pagetable, uint64 va, int read)
{
  uint64 mem;
  struct proc *p = myproc();
  

  if (va >= p->sz)
    return 0;
  va = PGROUNDDOWN(va);
  if(ismapped(pagetable, va)) {
    return 0;
  }
  mem = (uint64) kalloc();
  if(mem == 0)
    return 0;
  memset((void *) mem, 0, PGSIZE);
  if (mappages(p->pagetable, va, PGSIZE, mem, PTE_W|PTE_U|PTE_R) != 0) {
    kfree((void *)mem);
    return 0;
  }
  return mem;
}

int
ismapped(pagetable_t pagetable, uint64 va) {
  pte_t *pte = walk(pagetable, va, 0);
  if (pte == 0) {
    return 0;
  }
  if (*pte & PTE_V){
    return 1;
  }
  return 0;
}



#ifdef LAB_PGTBL
pte_t*
pgpte(pagetable_t pagetable, uint64 va) {
  return walk(pagetable, va, 0);
}
#endif
