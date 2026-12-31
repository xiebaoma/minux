#ifndef _MINUX_MUTEX_H
#define _MINUX_MUTEX_H

#include <minux/wait.h>

struct mutex {
	struct task_struct *owner;
	struct wait_queue waiters;
};

/* x86-64 内核不做动态重定位，静态锁的链表头在首次获取时建立。 */
#define MUTEX_INIT { 0 }
#define DEFINE_MUTEX(name) struct mutex name = MUTEX_INIT

void mutex_init(struct mutex *lock);

/*
 * 仅供 idle 路径建立后的普通任务使用。禁止在硬中断中或持有自旋锁时使用。
 * 不可递归。持锁时允许睡眠，任务退出或被销毁前必须由它自己解锁。
 * 所有使用者（包括已唤醒的等待者）返回前，锁必须保持有效。
 */
void mutex_lock(struct mutex *lock);
/* 被其他任务占用时立即返回 false。 */
bool mutex_trylock(struct mutex *lock);
void mutex_unlock(struct mutex *lock);

#endif /* _MINUX_MUTEX_H */
