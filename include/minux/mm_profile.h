#ifndef _MINUX_MM_PROFILE_H
#define _MINUX_MM_PROFILE_H

#include <minux/resource.h>

/* 只在单核关中断的 mm_dup/mm_destroy 期间采集当前阶段的数据。 */
extern struct minux_mm_usage *active_mm_usage;

#define MM_PROFILE_ADD(field, count) do { \
	if (active_mm_usage) \
		active_mm_usage->field += (count); \
} while (0)

#endif
