/* farfa_sys.h -- libfarfa's kernel calls (user/farfa/sys.c). */
#pragma once

long  fs_call(unsigned op, unsigned long a1, unsigned long a2, unsigned long a3,
              unsigned long a4, unsigned long a5);
void *fs_pages(unsigned long bytes);
void  fs_pages_free(void *p);
void  fs_page_decommit(void *p);
void  fs_close(long h);
long  fs_thread(void (*entry)(void *), void *arg, unsigned long stack);
__attribute__((noreturn)) void fs_thread_exit(void);
__attribute__((noreturn)) void fs_exit(int code);
void  fs_sleep_ms(unsigned ms);
void  fs_yield(void);
long  fs_event_new(int manual, int initial);
void  fs_event_set(long h);
int   fs_event_wait(long h, unsigned timeout_ms);

#define FCALL0(op)                fs_call((op), 0, 0, 0, 0, 0)
#define FCALL1(op, a)             fs_call((op), (unsigned long)(a), 0, 0, 0, 0)
#define FCALL2(op, a, b)          fs_call((op), (unsigned long)(a), (unsigned long)(b), 0, 0, 0)
#define FCALL3(op, a, b, c)       fs_call((op), (unsigned long)(a), (unsigned long)(b), (unsigned long)(c), 0, 0)
#define FCALL4(op, a, b, c, d)    fs_call((op), (unsigned long)(a), (unsigned long)(b), (unsigned long)(c), (unsigned long)(d), 0)
