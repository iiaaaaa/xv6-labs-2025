#include "kernel/types.h"
#include "kernel/fcntl.h"
#include "user/user.h"
#include "kernel/riscv.h"

static int
isalnumc(char c)
{
  return ('0' <= c && c <= '9') ||
         ('A' <= c && c <= 'Z') ||
         ('a' <= c && c <= 'z');
}

static int
is_marker(char *p)
{
  return p[0] == 'T' && p[1] == 'h' && p[2] == 'i' && p[3] == 's' &&
         p[4] == ' ' && p[5] == 'm' && p[6] == 'a' && p[7] == 'y' &&
         p[8] == ' ' && p[9] == 'h' && p[10] == 'e' && p[11] == 'l' &&
         p[12] == 'p' && p[13] == '.';
}

int
main(int argc, char *argv[])
{
  int size = 32 * PGSIZE;
  char *mem = sbrk(size);
  char *end = mem + size;
  char *p;

  if(mem == (char *)-1)
    exit(1);

  for(p = mem; p + 32 < end; p++){
    if(is_marker(p)){
      char *s = p + 16;
      int n = 0;

      while(s + n < end && isalnumc(s[n]))
        n++;

      if(n > 0){
        write(1, s, n);
        write(1, "\n", 1);
        exit(0);
      }
    }
  }

  exit(1);
}