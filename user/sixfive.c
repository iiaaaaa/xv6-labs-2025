#include "kernel/types.h"
#include "kernel/fcntl.h"
#include "user/user.h"

static int
is_separator(char c)
{
  return strchr(" -\r\t\n./,", c) != 0;
}

static void
finish_number(int value, int valid_start, int valid_end)
{
  if(valid_start && valid_end && (value % 5 == 0 || value % 6 == 0)){
    printf("%d\n", value);
  }
}

static int
process_file(char *path)
{
  int fd = open(path, O_RDONLY);

  if(fd < 0){
    fprintf(2, "sixfive: cannot open %s\n", path);
    return -1;
  }

  char c;
  int previous_is_separator = 1;
  int in_number = 0;
  int valid_start = 0;
  int value = 0;
  int n;

  while((n = read(fd, &c, 1)) == 1){
    if(c >= '0' && c <= '9'){
      if(!in_number){
        in_number = 1;
        valid_start = previous_is_separator;
        value = c - '0';
      }
      else{
        value = value * 10 + c - '0';
      }

      previous_is_separator = 0;
    }
    else{
      int current_is_separator = is_separator(c);

      if(in_number){
        finish_number(value, valid_start, current_is_separator);

        in_number = 0;
        valid_start = 0;
        value = 0;
      }

      previous_is_separator = current_is_separator;
    }
  }

  if(n < 0){
    fprintf(2, "sixfive: read error in %s\n", path);
    close(fd);
    return -1;
  }

  if(in_number){
    finish_number(value, valid_start, 1);
  }

  close(fd);
  return 0;
}

int
main(int argc, char *argv[])
{
  if(argc < 2){
    fprintf(2, "usage: sixfive file [file ...]\n");
    exit(1);
  }

  int failed = 0;

  for(int i = 1; i < argc; i++){
    if(process_file(argv[i]) < 0){
      failed = 1;
    }
  }

  exit(failed);
}