// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;

// pgtbltest grows a process by 8 superpages and then forks it.
// Parent and child therefore need 16 distinct 2-MiB regions.
#define NSUPER 16

#define SUPERSTART \
  (PHYSTOP - NSUPER * SUPERPGSIZE)

struct {
  struct spinlock lock;
  struct run *freelist;
} supermem;

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  initlock(&supermem.lock, "supermem");

  // Ordinary 4-KiB pages use memory below SUPERSTART.
  freerange(end, (void *)SUPERSTART);

  // Reserve the top of physical memory for 2-MiB pages.
  for(uint64 pa = SUPERSTART;
      pa < PHYSTOP;
      pa += SUPERPGSIZE){
    superfree((void *)pa);
  }
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= SUPERSTART)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if(r)
    kmem.freelist = r->next;
  release(&kmem.lock);

  if(r)
    memset((char*)r, 5, PGSIZE); // fill with junk
  return (void*)r;
}

void
superfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % SUPERPGSIZE) != 0 ||
     (uint64)pa < SUPERSTART ||
     (uint64)pa >= PHYSTOP)
    panic("superfree");

  // Fill with junk to catch dangling references.
  memset(pa, 1, SUPERPGSIZE);

  r = (struct run *)pa;

  acquire(&supermem.lock);
  r->next = supermem.freelist;
  supermem.freelist = r;
  release(&supermem.lock);
}

void *
superalloc(void)
{
  struct run *r;

  acquire(&supermem.lock);

  r = supermem.freelist;
  if(r)
    supermem.freelist = r->next;

  release(&supermem.lock);

  if(r)
    memset((char *)r, 5, SUPERPGSIZE);

  return (void *)r;
}
