/**
 * @file    syscalls.c
 * @brief   Minimal newlib system calls (STM32CubeIDE style).
 *
 * _write() is weak here and is overridden by App/Src/console.c, which sends
 * stdout/stderr to USART3. Everything else is a stub: no file system,
 * no processes.
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/times.h>

extern int __io_putchar(int ch) __attribute__((weak));
extern int __io_getchar(void) __attribute__((weak));

char *__env[1] = {0};
char **environ = __env;

/* Prototypes: newlib does not declare these for us, and -Wmissing-prototypes
 * style checks would otherwise complain. */
void initialise_monitor_handles(void);
int _getpid(void);
int _kill(int pid, int sig);
void _exit(int status);
int _read(int file, char *ptr, int len);
int _write(int file, char *ptr, int len);
int _close(int file);
int _fstat(int file, struct stat *st);
int _isatty(int file);
int _lseek(int file, int ptr, int dir);
int _open(char *path, int flags, ...);
int _wait(int *status);
int _unlink(char *name);
int _times(struct tms *buf);
int _stat(char *file, struct stat *st);
int _link(char *old, char *new_name);
int _fork(void);
int _execve(char *name, char **argv, char **env);

void initialise_monitor_handles(void)
{
}

int _getpid(void)
{
    return 1;
}

int _kill(int pid, int sig)
{
    (void)pid;
    (void)sig;
    errno = EINVAL;
    return -1;
}

void _exit(int status)
{
    _kill(status, -1);
    while (1) {
    }
}

__attribute__((weak)) int _read(int file, char *ptr, int len)
{
    (void)file;
    int n = 0;
    if (__io_getchar == NULL) {
        return 0;
    }
    for (n = 0; n < len; n++) {
        *ptr++ = (char)__io_getchar();
    }
    return n;
}

__attribute__((weak)) int _write(int file, char *ptr, int len)
{
    (void)file;
    if (__io_putchar != NULL) {
        for (int i = 0; i < len; i++) {
            __io_putchar(*ptr++);
        }
    }
    return len;
}

int _close(int file)
{
    (void)file;
    return -1;
}

int _fstat(int file, struct stat *st)
{
    (void)file;
    st->st_mode = S_IFCHR;
    return 0;
}

int _isatty(int file)
{
    (void)file;
    return 1;
}

int _lseek(int file, int ptr, int dir)
{
    (void)file;
    (void)ptr;
    (void)dir;
    return 0;
}

int _open(char *path, int flags, ...)
{
    (void)path;
    (void)flags;
    return -1;
}

int _wait(int *status)
{
    (void)status;
    errno = ECHILD;
    return -1;
}

int _unlink(char *name)
{
    (void)name;
    errno = ENOENT;
    return -1;
}

int _times(struct tms *buf)
{
    (void)buf;
    return -1;
}

int _stat(char *file, struct stat *st)
{
    (void)file;
    st->st_mode = S_IFCHR;
    return 0;
}

int _link(char *old, char *new_name)
{
    (void)old;
    (void)new_name;
    errno = EMLINK;
    return -1;
}

int _fork(void)
{
    errno = EAGAIN;
    return -1;
}

int _execve(char *name, char **argv, char **env)
{
    (void)name;
    (void)argv;
    (void)env;
    errno = ENOMEM;
    return -1;
}
