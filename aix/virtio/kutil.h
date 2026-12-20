/*
 * What an AIX kernel extension built here has in place of libcsys.a, which a
 * system without bos.adt.syscalls lacks: the string functions the compiler and
 * the drivers call, a delay in microseconds, and driver messages.
 */
#ifndef _KUTIL_H_
#define _KUTIL_H_

#include <sys/types.h>

void	*memcpy(void *, const void *, size_t);
void	*memmove(void *, const void *, size_t);
void	*memset(void *, int, size_t);
int	memcmp(const void *, const void *, size_t);
size_t	strlen(const char *);
int	strcmp(const char *, const char *);
int	strncmp(const char *, const char *, size_t);
/* Copy at most n - 1 bytes and terminate, as strlcpy does. */
void	kstrlcpy(char *, const char *, size_t);

/* Busy-wait for at least us microseconds; for short waits only. */
void	kdelay_us(unsigned int us);

/*
 * Driver messages.  The kernel's printf reaches no log on a running system;
 * bsdlog is syslog's kernel facility (kern.* in /etc/syslog.conf).
 */
extern void bsdlog(int, const char *, ...);
#define KMSG_PRI	(0 << 3 | 5)		/* LOG_KERN | LOG_NOTICE */
#define kmsg(...)	bsdlog(KMSG_PRI, __VA_ARGS__)

#endif /* _KUTIL_H_ */
