#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
int use(void) { int fd = open("/nonexistent", O_RDONLY); return fd * 10000 + ioctl(-1, 1, 0) * 100 + close(-1); }
