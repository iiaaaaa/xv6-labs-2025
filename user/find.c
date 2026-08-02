#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fs.h"
#include "kernel/fcntl.h"
#include "kernel/param.h"
#include "user/user.h"

static int
strncmp(const char *p, const char *q, uint n)
{
  while(n > 0){
    if(*p != *q || *p == '\0' || *q == '\0')
      return (unsigned char)*p - (unsigned char)*q;
    p++;
    q++;
    n--;
  }

  return 0;
}

static int exec_mode;
static int exec_argc;
static char *exec_argv[MAXARG];

static int
name_matches(char *path, char *target)
{
  char *end = path + strlen(path);

  while(end > path && *(end - 1) == '/')
    end--;

  char *start = end;

  while(start > path && *(start - 1) != '/')
    start--;

  int len = end - start;

  if(strlen(target) != len)
    return 0;

  return strncmp(start, target, len) == 0;
}

static void
execute_for_file(char *path)
{
  if(exec_argc + 2 > MAXARG){
    fprintf(2, "find: too many exec arguments\n");
    return;
  }

  exec_argv[exec_argc] = path;
  exec_argv[exec_argc + 1] = 0;

  int pid = fork();

  if(pid < 0){
    fprintf(2, "find: fork failed\n");
    exec_argv[exec_argc] = 0;
    return;
  }

  if(pid == 0){
    exec(exec_argv[0], exec_argv);
    fprintf(2, "find: exec %s failed\n", exec_argv[0]);
    exit(1);
  }

  wait(0);
  exec_argv[exec_argc] = 0;
}

static void
handle_match(char *path)
{
  if(exec_mode)
    execute_for_file(path);
  else
    printf("%s\n", path);
}

static void
find(char *path, char *target)
{
  int fd;
  struct stat st;
  struct dirent de;
  char buf[MAXPATH];
  char *p;

  fd = open(path, O_RDONLY);

  if(fd < 0){
    fprintf(2, "find: cannot open %s\n", path);
    return;
  }

  if(fstat(fd, &st) < 0){
    fprintf(2, "find: cannot stat %s\n", path);
    close(fd);
    return;
  }

  switch(st.type){
  case T_FILE:
  case T_DEVICE:
    if(name_matches(path, target))
      handle_match(path);
    break;

  case T_DIR:
    if(strlen(path) + 1 + DIRSIZ + 1 > sizeof(buf)){
      fprintf(2, "find: path too long %s\n", path);
      break;
    }

    strcpy(buf, path);
    p = buf + strlen(buf);

    if(p > buf && *(p - 1) != '/')
      *p++ = '/';

    while(read(fd, &de, sizeof(de)) == sizeof(de)){
      if(de.inum == 0)
        continue;

      memmove(p, de.name, DIRSIZ);
      p[DIRSIZ] = 0;

      if(strcmp(p, ".") == 0 ||
         strcmp(p, "..") == 0)
        continue;

      find(buf, target);
    }
    break;
  }

  close(fd);
}

int
main(int argc, char *argv[])
{
  if(argc < 3){
    fprintf(2,
            "usage: find path name "
            "[-exec command [arg ...]]\n");
    exit(1);
  }

  if(argc == 3){
    exec_mode = 0;
  }else{
    if(argc < 5 || strcmp(argv[3], "-exec") != 0){
      fprintf(2,
              "usage: find path name "
              "[-exec command [arg ...]]\n");
      exit(1);
    }

    exec_mode = 1;
    exec_argc = argc - 4;

    if(exec_argc + 2 > MAXARG){
      fprintf(2, "find: too many arguments\n");
      exit(1);
    }

    for(int i = 0; i < exec_argc; i++)
      exec_argv[i] = argv[i + 4];

    exec_argv[exec_argc] = 0;
  }

  find(argv[1], argv[2]);
  exit(0);
}