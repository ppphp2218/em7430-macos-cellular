/*
 * atport_lock.h - EM7430 AT 口（IF3）跨进程互斥锁
 *
 * 背景：AT 口 IF3 被多个进程共享——
 *   - 常驻 Helper 通过 em74xx_status / em74xx_operator 每 2s 查询信号/运营商
 *   - 菜单栏 App 通过 em74xx_sms 读写/发送短信
 * 这些进程各自独立 claim(3)，并发时会得到 LIBUSB_ERROR_ACCESS(-3)。
 *
 * 方案：所有访问 AT 口的工具在 claim 前先对一个共享文件加 flock(EX)，
 * 串行化整个 AT 会话（claim → 命令 → release）。锁文件放在 /tmp，
 * root 与普通用户都可读写，位图一致。
 *
 * 注意：flock 基于打开的文件描述符，进程退出自动释放，无需显式解锁，
 * 即使异常退出也不会留下死锁。
 */
#ifndef ATPORT_LOCK_H
#define ATPORT_LOCK_H

#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <time.h>

#define ATPORT_LOCK_PATH "/tmp/em7430-atport.lock"

/* 获取 AT 口互斥锁（阻塞等待，最长约 max_seconds 秒）。
 * 返回锁文件 fd；失败返回 -1。 */
static int atport_lock_acquire(int max_seconds)
{
    int fd = open(ATPORT_LOCK_PATH, O_CREAT | O_RDWR, 0666);
    if (fd < 0)
        return -1;

    /* 阻塞式 flock，但外部用一个死循环 + 超时给出上限 */
    time_t deadline = time(NULL) + (max_seconds > 0 ? max_seconds : 15);
    while (1) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0)
            return fd;
        if (time(NULL) >= deadline)
            break;
        usleep(50000);  /* 50ms */
    }

    close(fd);
    return -1;
}

/* 释放锁（可选；进程退出也会自动释放）。 */
static void atport_lock_release(int fd)
{
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
}

#endif /* ATPORT_LOCK_H */