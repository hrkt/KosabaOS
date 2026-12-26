#ifndef KOSABAOS_SYSCALL_H
#define KOSABAOS_SYSCALL_H

#include <stdint.h>

struct arch_trap_frame;

/* syscall.h -- システムコール番号・カーネル errno 定数・共通ディスパッチ
 * 仕様の正本は doc/syscalls.md。 */

#define SYS_PUTC 1
#define SYS_GETC 2
#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_READDIR 7
#define SYS_EXEC 8
#define SYS_CREATE 9
#define SYS_WRITE 10
#define SYS_TASKS 11
#define SYS_UNLINK 12
#define SYS_MKDIR 13
#define SYS_RMDIR 14
#define SYS_CHDIR 15
#define SYS_GETCWD 16
#define SYS_LSEEK 17
#define SYS_DUP2 18
#define SYS_FD_KIND 19
#define SYS_JOB_RUN 20
#define SYS_JOB_LIST 21
#define SYS_JOB_WAIT 22
#define SYS_JOB_KILL 23
#define SYS_MMAP 24
#define SYS_MUNMAP 25
#define SYS_EXEC_ARGV 26
#define SYS_JOB_RUN_ARGV 27
#define SYS_SIG_DISPOSITION 28
#define SYS_CONSOLE_MODE 29
#define SYS_KLOG_READ 30
#define SYS_UPTIME 31
#define SYS_PERF_READ 33
#define SYS_SLEEP_MS 34
#define SYS_KERNEL_VERSION 35
#define SYS_KLOG_WRITE 36
#define SYS_AUDIO_OPEN 40
#define SYS_AUDIO_WRITE 41
#define SYS_AUDIO_CLOSE 42
#define SYS_GFX_INFO 43
#define SYS_GFX_CLEAR 44
#define SYS_GFX_RECT 45
#define SYS_GFX_TEXT 46
#define SYS_GFX_LINE 47
#define SYS_OLED_TEXT 48
#define SYS_OLED_CLEAR 49
#define SYS_AUDIO_SET_VOLUME 50
#define SYS_GFX_LAYOUT 51
#define SYS_SAVER_QUERY 52
#define SYS_AUDIO_CLOCK 53
#define SYS_CONSOLE_SET_OUT 54
#define SYS_CONSOLE_READ 55
#define SYS_OLED_LINE 56
#define SYS_INPUT_EVENT 57
#define SYS_CONSOLE_UNGETC 58
#define SYS_HOST_BRIDGE 59
/* 60〜 はファイル管理の続き (doc/syscalls.md) */
#define SYS_CHMOD 60
#define SYS_FILE_MODE 61
#define SYS_FSTAT 64
#define SYS_STAT 65
#define SYS_PIPE 67
#define SYS_READV 68
#define SYS_WRITEV 69
/* 70〜 は表示バッファ (WM 段2) */
#define SYS_FB_CLAIM 70
#define SYS_FB_FLUSH 71
/* 80〜 はプロセスの続き (doc/fork-design.md) */
#define SYS_GETPID 83
#define SYS_KILL 84
#define SYS_SIG_MASK 85
/* 86〜 はファイル管理の続き 2 (doc/file-lock-design.md) */
#define SYS_OPEN_EX 86
#define SYS_FLOCK 87
#define SYS_FSYNC 88
#define SYS_FTRUNCATE 89

/* 新規 4 本 (86〜89) のエラー番号 (負で返す。数値は IwaC libc と一致) */
#define K_EPERM 1
#define K_ENOENT 2
#define K_EINTR 4
#define K_EIO 5
#define K_EBADF 9
#define K_EWOULDBLOCK 11  /* EAGAIN と同じ値 */
#define K_ENOMEM 12
#define K_EACCES 13
#define K_EFAULT 14
#define K_EEXIST 17
#define K_ENOTDIR 20
#define K_EISDIR 21
#define K_EINVAL 22
#define K_EMFILE 24
#define K_EFBIG 27
#define K_ENOSPC 28
#define K_EROFS 30
#define K_EDEADLK 35
#define K_ENAMETOOLONG 36
#define K_ENOSYS 78

/* open_ex (86) の flags */
#define OPEN_EX_CREAT    (1 << 2)
#define OPEN_EX_EXCL     (1 << 3)
#define OPEN_EX_TRUNC    (1 << 4)
#define OPEN_EX_APPEND   (1 << 5)
#define OPEN_EX_SHLOCK   (1 << 6)
#define OPEN_EX_EXLOCK   (1 << 7)
#define OPEN_EX_NONBLOCK (1 << 8)
#define OPEN_EX_KNOWN    0x1FF

/* 待ちのポーリングで回す周期仕事 (doc/realtime-design.md) */
void trap_poll_priority(void);

/* ホストブリッジの所有者終了時リセット (signal.c から呼ぶ) */
void bridge_reset_owner(int runner);

/* システムコール全体のディスパッチ (arch の trap_handler から呼ぶ) */
int syscall_dispatch(struct arch_trap_frame *frame);

#endif
