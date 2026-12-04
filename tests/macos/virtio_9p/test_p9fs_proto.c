/*
 * Host test of macos/virtio_9p/p9fs_proto.c, the 9P2000.L client of Virtio9P.kext: each
 * request against the bytes the protocol defines, each reply taken apart, and replies that
 * are short, lie about their size, carry an Rlerror or the wrong type. The device is a fake
 * p9t_rpc; the kernel headers are tests/macos/shim.
 *
 *   make -C tests
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p9fs.h"
#include "p9_transport.h"

#define MSG_SIZE	8192

static u_int8_t tbuf[MSG_SIZE], rbuf[MSG_SIZE];
static struct p9mount pm;
static int dev;			/* the transport handle's target */

/* The fake device: what was sent, and what it answers. */
static unsigned int sent, n_rpc;
static int rpc_err;
static u_int8_t reply[MSG_SIZE];
static unsigned int reply_len;

/* The channel's sleep and wakeup. A sleeper here stands for another thread finishing. */
static int n_sleep, n_wakeup;

int
tsleep(void *chan, int pri, const char *wmesg, int timo)
{
	(void)pri;
	(void)wmesg;
	(void)timo;
	assert(chan == &pm.pm_chan);
	assert(pm.pm_chanwant);
	n_sleep++;
	pm.pm_chan = 0;		/* the holder lets go */
	return 0;
}

void
wakeup(void *chan)
{
	assert(chan == &pm.pm_chan);
	n_wakeup++;
}

int
p9t_rpc(void *handle, unsigned int tlen, unsigned int *rlen)
{
	assert(handle == &dev);
	assert(pm.pm_chan);	/* only ever with the channel held */
	assert(tlen <= pm.pm_msize);
	n_rpc++;
	sent = tlen;
	if (rpc_err != 0)
		return rpc_err;
	memcpy(rbuf, reply, reply_len);
	*rlen = reply_len;
	return 0;
}

/* -------- building bytes, independently of the code under test -------- */

struct wb {
	u_int8_t	b[MSG_SIZE];
	unsigned int	n;
};

static void w8(struct wb *w, unsigned v) { w->b[w->n++] = (u_int8_t)v; }
static void w16(struct wb *w, unsigned v) { w8(w, v & 0xff); w8(w, (v >> 8) & 0xff); }
static void w32(struct wb *w, u_int32_t v) { w16(w, v & 0xffff); w16(w, v >> 16); }
static void w64(struct wb *w, u_int64_t v) { w32(w, (u_int32_t)v); w32(w, (u_int32_t)(v >> 32)); }

static void
wstr(struct wb *w, const char *s)
{
	size_t len = strlen(s);

	w16(w, (unsigned)len);
	memcpy(w->b + w->n, s, len);
	w->n += (unsigned)len;
}

static void
wqid(struct wb *w, unsigned type, u_int32_t version, u_int64_t path)
{
	w8(w, type);
	w32(w, version);
	w64(w, path);
}

/* A message: size[4] type[1] tag[2], then the body. */
static void
msg(struct wb *m, unsigned type, unsigned tag, const struct wb *body)
{
	m->n = 0;
	w32(m, 7 + (body ? body->n : 0));
	w8(m, type);
	w16(m, tag);
	if (body != NULL) {
		memcpy(m->b + m->n, body->b, body->n);
		m->n += body->n;
	}
}

static void
set_reply(unsigned type, const struct wb *body)
{
	struct wb m;

	msg(&m, type, 1, body);
	memcpy(reply, m.b, m.n);
	reply_len = m.n;
}

static void
set_rlerror(u_int32_t linux_errno)
{
	struct wb b = { {0}, 0 };

	w32(&b, linux_errno);
	set_reply(7, &b);
}

/* The last request was exactly type, tag 1 and this body. */
static void
sent_is(unsigned type, const struct wb *body)
{
	struct wb m;

	msg(&m, type, 1, body);
	if (sent != m.n || memcmp(tbuf, m.b, m.n) != 0) {
		unsigned int i;

		fprintf(stderr, "sent %u bytes, want %u\n got:", sent, m.n);
		for (i = 0; i < sent; i++)
			fprintf(stderr, " %02x", tbuf[i]);
		fprintf(stderr, "\nwant:");
		for (i = 0; i < m.n; i++)
			fprintf(stderr, " %02x", m.b[i]);
		fprintf(stderr, "\n");
		abort();
	}
}

#define BODY(w)		struct wb w; w.n = 0

static void
reset(void)
{
	free(pm.pm_fidmap);
	memset(&pm, 0, sizeof(pm));
	pm.pm_dev = &dev;
	pm.pm_tbuf = tbuf;
	pm.pm_rbuf = rbuf;
	pm.pm_msize = MSG_SIZE;
	pm.pm_iosize = MSG_SIZE - P9_IOHDRSZ;
	pm.pm_fidmap = calloc(P9_MAXFIDS / 8, 1);
	assert(pm.pm_fidmap != NULL);
	strcpy(pm.pm_args.uname, "nobody");
	strcpy(pm.pm_args.aname, "/export");
	pm.pm_args.n_uname = 501;
	rpc_err = 0;
	n_rpc = 0;
	sent = 0;
	n_sleep = n_wakeup = 0;
}

/* Every call leaves the channel free. */
#define FREE()		assert(pm.pm_chan == 0)

/* -------- the tests -------- */

static void
test_errno(void)
{
	/* Linux's numbers that differ from Darwin's, named by the host's own constants. */
	assert(p9_errno(11) == EAGAIN);
	assert(p9_errno(35) == EDEADLK);
	assert(p9_errno(36) == ENAMETOOLONG);
	assert(p9_errno(37) == ENOLCK);
	assert(p9_errno(38) == ENOSYS);
	assert(p9_errno(39) == ENOTEMPTY);
	assert(p9_errno(40) == ELOOP);
	assert(p9_errno(75) == EOVERFLOW);
	assert(p9_errno(90) == EMSGSIZE);
	assert(p9_errno(95) == EOPNOTSUPP);
	assert(p9_errno(110) == ETIMEDOUT);
	assert(p9_errno(116) == ESTALE);
	assert(p9_errno(122) == EDQUOT);
	/* 1 to 34 are the same on both. */
	assert(p9_errno(1) == EPERM);
	assert(p9_errno(2) == ENOENT);
	assert(p9_errno(13) == EACCES);
	assert(p9_errno(28) == ENOSPC);
	assert(p9_errno(34) == ERANGE);
	/* Nothing, or something without an equivalent, is EIO. */
	assert(p9_errno(0) == EIO);
	assert(p9_errno(71) == EIO);
	assert(p9_errno(100000) == EIO);
}

static void
test_fids(void)
{
	u_int32_t i;

	reset();
	assert(p9_fid_alloc(&pm) == 0);
	assert(p9_fid_alloc(&pm) == 1);
	assert(p9_fid_alloc(&pm) == 2);
	p9_fid_free(&pm, 1);
	/* The search goes on from the last one handed out, so a freed fid rests a while. */
	assert(p9_fid_alloc(&pm) == 3);
	p9_fid_free(&pm, P9_NOFID);		/* ignored */
	p9_fid_free(&pm, P9_MAXFIDS);		/* ignored */

	/* At the end of the map it wraps around, past the ones in use, to the freed 1. */
	pm.pm_fidnext = P9_MAXFIDS - 1;
	assert(p9_fid_alloc(&pm) == P9_MAXFIDS - 1);
	assert(p9_fid_alloc(&pm) == 1);
	assert(pm.pm_fidnext == 2);

	/* With every fid taken there is none. */
	for (i = 0; i < P9_MAXFIDS / 8; i++)
		pm.pm_fidmap[i] = 0xff;
	assert(p9_fid_alloc(&pm) == P9_NOFID);
	p9_fid_free(&pm, 12345);
	assert(p9_fid_alloc(&pm) == 12345);
}

static void
test_version(void)
{
	static const u_int8_t want[] = {
		21, 0, 0, 0,  100,  0xff, 0xff,		/* Tversion, NOTAG */
		0x00, 0x20, 0, 0,			/* msize 8192 */
		8, 0, '9', 'P', '2', '0', '0', '0', '.', 'L'
	};
	BODY(b);

	reset();
	w32(&b, 4096 + 24);
	wstr(&b, "9P2000.L");
	set_reply(101, &b);
	assert(p9_version(&pm) == 0);
	assert(sent == sizeof(want) && memcmp(tbuf, want, sizeof(want)) == 0);
	/* The server's smaller msize is the one used, and decides the I/O size. */
	assert(pm.pm_msize == 4096 + 24);
	assert(pm.pm_iosize == 4096);
	FREE();

	/* A larger one is not. */
	reset();
	b.n = 0;
	w32(&b, 1 << 20);
	wstr(&b, "9P2000.L");
	set_reply(101, &b);
	assert(p9_version(&pm) == 0);
	assert(pm.pm_msize == MSG_SIZE && pm.pm_iosize == MSG_SIZE - P9_IOHDRSZ);

	/* Too small to be of use. */
	reset();
	b.n = 0;
	w32(&b, 1024);
	wstr(&b, "9P2000.L");
	set_reply(101, &b);
	assert(p9_version(&pm) == EIO);
	assert(pm.pm_msize == MSG_SIZE);

	/* Another dialect. */
	reset();
	b.n = 0;
	w32(&b, MSG_SIZE);
	wstr(&b, "9P2000");
	set_reply(101, &b);
	assert(p9_version(&pm) == EPROTONOSUPPORT);
	reset();
	b.n = 0;
	w32(&b, MSG_SIZE);
	wstr(&b, "9P2000.u");
	set_reply(101, &b);
	assert(p9_version(&pm) == EPROTONOSUPPORT);

	/* A version string longer than the reply. */
	reset();
	b.n = 0;
	w32(&b, MSG_SIZE);
	w16(&b, 200);
	set_reply(101, &b);
	assert(p9_version(&pm) == EIO);
	FREE();
}

static void
test_attach(void)
{
	struct p9_qid q;
	BODY(want);
	BODY(b);

	reset();
	wqid(&b, P9_QTDIR, 7, 0x0102030405060708ULL);
	set_reply(105, &b);
	memset(&q, 0, sizeof(q));
	assert(p9_attach(&pm, 0, &q) == 0);
	w32(&want, 0);
	w32(&want, P9_NOFID);
	wstr(&want, "nobody");
	wstr(&want, "/export");
	w32(&want, 501);
	sent_is(104, &want);
	assert(q.type == P9_QTDIR && q.version == 7 && q.path == 0x0102030405060708ULL);

	/* A reply too short for its qid. */
	b.n = 5;
	set_reply(105, &b);
	assert(p9_attach(&pm, 0, &q) == EIO);
	/* Refused. */
	set_rlerror(13);
	assert(p9_attach(&pm, 0, &q) == EACCES);
	FREE();
}

static void
test_walk(void)
{
	static const u_int8_t want[] = {
		24, 0, 0, 0,  110,  1, 0,
		5, 0, 0, 0,  6, 0, 0, 0,  1, 0,  5, 0, 'h', 'e', 'l', 'l', 'o'
	};
	struct p9_qid q;
	u_int32_t fid = 5, nofid = P9_NOFID, newfid;
	BODY(b);

	reset();
	newfid = 6;
	pm.pm_fidmap[0] = 0x60;			/* 5 and 6 in use */
	w16(&b, 1);
	wqid(&b, 0, 3, 99);
	set_reply(111, &b);
	assert(p9_walk(&pm, &fid, newfid, "hello", 5, &q) == 0);
	assert(sent == sizeof(want) && memcmp(tbuf, want, sizeof(want)) == 0);
	assert(q.version == 3 && q.path == 99);
	assert(pm.pm_fidmap[0] == 0x60);	/* newfid stays */

	/* A clone: no names, no qids. */
	b.n = 0;
	w16(&b, 0);
	set_reply(111, &b);
	assert(p9_walk(&pm, &fid, newfid, NULL, 0, NULL) == 0);
	{
		BODY(w);
		w32(&w, 5);
		w32(&w, 6);
		w16(&w, 0);
		sent_is(110, &w);
	}

	/* The name is not there: no qid in the reply. newfid goes back to the allocator. */
	set_reply(111, &b);
	assert(p9_walk(&pm, &fid, newfid, "nothere", 7, &q) == ENOENT);
	assert(pm.pm_fidmap[0] == 0x20);

	/* An Rlerror frees newfid too. */
	pm.pm_fidmap[0] = 0x60;
	set_rlerror(2);
	assert(p9_walk(&pm, &fid, newfid, "x", 1, &q) == ENOENT);
	assert(pm.pm_fidmap[0] == 0x20);

	/* A node whose fid has gone sends nothing, and also frees newfid. */
	pm.pm_fidmap[0] = 0x60;
	n_rpc = 0;
	assert(p9_walk(&pm, &nofid, newfid, "x", 1, &q) == EBADF);
	assert(n_rpc == 0);
	assert(pm.pm_fidmap[0] == 0x20);

	/* A name longer than a message is ENAMETOOLONG, and nothing is sent. */
	{
		static char longname[MSG_SIZE];

		memset(longname, 'a', sizeof(longname));
		pm.pm_fidmap[0] = 0x60;
		assert(p9_walk(&pm, &fid, newfid, longname, sizeof(longname), &q) == ENAMETOOLONG);
		assert(n_rpc == 0);
		assert(pm.pm_fidmap[0] == 0x20);
		/* So is one longer than a 9P string can be. */
		pm.pm_fidmap[0] = 0x60;
		assert(p9_walk(&pm, &fid, newfid, longname, 0x10000, &q) == ENAMETOOLONG);
		/* And a negative length, which no caller should ever pass. */
		pm.pm_fidmap[0] = 0x60;
		assert(p9_walk(&pm, &fid, newfid, longname, -1, &q) == ENAMETOOLONG);
	}
	FREE();
}

static void
test_clunk(void)
{
	BODY(w);

	reset();
	pm.pm_fidmap[0] = 0x08;			/* fid 3 */
	set_reply(121, NULL);
	assert(p9_clunk(&pm, 3) == 0);
	w32(&w, 3);
	sent_is(120, &w);
	assert(pm.pm_fidmap[0] == 0);

	/* The fid is free afterwards whatever the server says. */
	pm.pm_fidmap[0] = 0x08;
	set_rlerror(9);
	assert(p9_clunk(&pm, 3) == EBADF);
	assert(pm.pm_fidmap[0] == 0);

	/* No fid, no message. */
	n_rpc = 0;
	assert(p9_clunk(&pm, P9_NOFID) == 0);
	assert(n_rpc == 0);
	FREE();
}

static void
test_open_create(void)
{
	struct p9_qid q;
	u_int32_t fid = 9, nofid = P9_NOFID;
	BODY(w);
	BODY(b);

	reset();
	wqid(&b, 0, 1, 2);
	w32(&b, 0);
	set_reply(13, &b);
	assert(p9_lopen(&pm, &fid, P9_RDWR | P9_APPEND) == 0);
	w32(&w, 9);
	w32(&w, P9_RDWR | P9_APPEND);
	sent_is(12, &w);
	assert(p9_lopen(&pm, &nofid, P9_RDONLY) == EBADF);

	set_reply(15, &b);
	q.path = 0;
	assert(p9_lcreate(&pm, &fid, "new", 3, P9_CREAT | P9_EXCL | P9_WRONLY, 0644, 20, &q) == 0);
	w.n = 0;
	w32(&w, 9);
	wstr(&w, "new");
	w32(&w, P9_CREAT | P9_EXCL | P9_WRONLY);
	w32(&w, 0644);
	w32(&w, 20);
	sent_is(14, &w);
	assert(q.path == 2 && q.version == 1);
	set_rlerror(17);
	assert(p9_lcreate(&pm, &fid, "new", 3, P9_CREAT | P9_EXCL, 0644, 20, &q) == EEXIST);
	assert(p9_lcreate(&pm, &nofid, "new", 3, 0, 0644, 20, &q) == EBADF);
	FREE();
}

static void
test_getattr_setattr(void)
{
	struct p9_attr a;
	struct p9_setattr sa;
	u_int32_t fid = 4, nofid = P9_NOFID;
	BODY(w);
	BODY(b);

	reset();
	w64(&b, P9_GETATTR_BASIC);		/* valid */
	wqid(&b, 0, 5, 0xabcdef);
	w32(&b, 0100644);
	w32(&b, 501);
	w32(&b, 20);
	w64(&b, 2);				/* nlink */
	w64(&b, 0);				/* rdev */
	w64(&b, 0x123456789ULL);		/* size, over 4 GiB */
	w64(&b, 4096);
	w64(&b, 9);
	w64(&b, 1000);
	w64(&b, 1);
	w64(&b, 2000);
	w64(&b, 2);
	w64(&b, 3000);
	w64(&b, 3);
	w64(&b, 0); w64(&b, 0); w64(&b, 0); w64(&b, 0);	/* btime, gen, data_version */
	set_reply(25, &b);
	memset(&a, 0, sizeof(a));
	assert(p9_getattr(&pm, &fid, &a) == 0);
	w32(&w, 4);
	w64(&w, P9_GETATTR_BASIC);
	sent_is(24, &w);
	assert(a.qid.path == 0xabcdef && a.qid.version == 5);
	assert(a.mode == 0100644 && a.uid == 501 && a.gid == 20 && a.nlink == 2);
	assert(a.size == 0x123456789ULL && a.blksize == 4096 && a.blocks == 9);
	assert(a.atime_sec == 1000 && a.atime_nsec == 1);
	assert(a.mtime_sec == 2000 && a.mtime_nsec == 2);
	assert(a.ctime_sec == 3000 && a.ctime_nsec == 3);

	/* Cut short in the middle of the times. */
	b.n = 80;
	set_reply(25, &b);
	assert(p9_getattr(&pm, &fid, &a) == EIO);
	assert(p9_getattr(&pm, &nofid, &a) == EBADF);

	memset(&sa, 0, sizeof(sa));
	sa.valid = P9_SETATTR_SIZE | P9_SETATTR_MTIME | P9_SETATTR_MTIME_SET;
	sa.size = 0x100000000ULL;
	sa.mtime_sec = 77;
	sa.mtime_nsec = 88;
	set_reply(27, NULL);
	assert(p9_setattr(&pm, &fid, &sa) == 0);
	w.n = 0;
	w32(&w, 4);
	w32(&w, sa.valid);
	w32(&w, 0);
	w32(&w, 0);
	w32(&w, 0);
	w64(&w, 0x100000000ULL);
	w64(&w, 0);
	w64(&w, 0);
	w64(&w, 77);
	w64(&w, 88);
	sent_is(26, &w);
	set_rlerror(1);
	assert(p9_setattr(&pm, &fid, &sa) == EPERM);
	assert(p9_setattr(&pm, &nofid, &sa) == EBADF);
	FREE();
}

static void
test_read_write(void)
{
	u_int8_t data[MSG_SIZE];
	u_int32_t fid = 8, nofid = P9_NOFID, got, done;
	BODY(w);
	BODY(b);

	reset();
	w32(&b, 5);
	memcpy(b.b + b.n, "hello", 5);
	b.n += 5;
	set_reply(117, &b);
	assert(p9_read(&pm, &fid, 0x200000000ULL, 100, data, &got) == 0);
	assert(got == 5 && memcmp(data, "hello", 5) == 0);
	w32(&w, 8);
	w64(&w, 0x200000000ULL);
	w32(&w, 100);
	sent_is(116, &w);

	/* At most pm_iosize is asked for. */
	assert(p9_read(&pm, &fid, 0, MSG_SIZE * 2, data, &got) == 0);
	w.n = 0;
	w32(&w, 8);
	w64(&w, 0);
	w32(&w, MSG_SIZE - P9_IOHDRSZ);
	sent_is(116, &w);

	/* More data than was asked for, or than the reply holds, is a broken server. */
	assert(p9_read(&pm, &fid, 0, 4, data, &got) == EIO);
	assert(got == 0);
	b.n = 0;
	w32(&b, 50);
	memcpy(b.b + b.n, "short", 5);
	b.n += 5;
	set_reply(117, &b);
	assert(p9_read(&pm, &fid, 0, 100, data, &got) == EIO);
	b.n = 2;
	set_reply(117, &b);
	assert(p9_read(&pm, &fid, 0, 100, data, &got) == EIO);
	assert(p9_read(&pm, &nofid, 0, 100, data, &got) == EBADF);

	/* Treaddir is the same exchange under its own types. */
	b.n = 0;
	w32(&b, 3);
	memcpy(b.b + b.n, "abc", 3);
	b.n += 3;
	set_reply(41, &b);
	assert(p9_readdir(&pm, &fid, 17, 512, data, &got) == 0);
	assert(got == 3 && memcmp(data, "abc", 3) == 0);
	w.n = 0;
	w32(&w, 8);
	w64(&w, 17);
	w32(&w, 512);
	sent_is(40, &w);
	/* An Rread to a Treaddir is the wrong reply. */
	set_reply(117, &b);
	assert(p9_readdir(&pm, &fid, 17, 512, data, &got) == EIO);

	/* Twrite carries the data in the message. */
	memset(data, 'z', sizeof(data));
	b.n = 0;
	w32(&b, 6);
	set_reply(119, &b);
	assert(p9_write(&pm, &fid, 4096, 6, "abcdef", &done) == 0);
	assert(done == 6);
	w.n = 0;
	w32(&w, 8);
	w64(&w, 4096);
	w32(&w, 6);
	memcpy(w.b + w.n, "abcdef", 6);
	w.n += 6;
	sent_is(118, &w);
	/* Clamped to pm_iosize, which fits a message exactly. */
	b.n = 0;
	w32(&b, MSG_SIZE - P9_IOHDRSZ);
	set_reply(119, &b);
	assert(p9_write(&pm, &fid, 0, MSG_SIZE, data, &done) == 0);
	assert(done == MSG_SIZE - P9_IOHDRSZ);
	assert(sent == MSG_SIZE - 1);
	/* A server that wrote more than it got. */
	b.n = 0;
	w32(&b, 7);
	set_reply(119, &b);
	assert(p9_write(&pm, &fid, 0, 6, "abcdef", &done) == EIO);
	assert(done == 0);
	assert(p9_write(&pm, &nofid, 0, 6, "abcdef", &done) == EBADF);
	/* An I/O size larger than what is left of the message cannot be sent. */
	pm.pm_iosize = MSG_SIZE;
	n_rpc = 0;
	assert(p9_write(&pm, &fid, 0, MSG_SIZE, data, &done) == ENAMETOOLONG);
	assert(n_rpc == 0);
	FREE();
}

static void
test_namespace(void)
{
	struct p9_qid q;
	char link[16];
	u_int32_t dfid = 2, fid = 3, nofid = P9_NOFID, len;
	BODY(w);
	BODY(b);

	reset();
	wqid(&b, P9_QTDIR, 0, 55);
	set_reply(73, &b);
	assert(p9_mkdir(&pm, &dfid, "dir", 3, 0755, 20, &q) == 0);
	w32(&w, 2);
	wstr(&w, "dir");
	w32(&w, 0755);
	w32(&w, 20);
	sent_is(72, &w);
	assert(q.type == P9_QTDIR && q.path == 55);
	assert(p9_mkdir(&pm, &nofid, "dir", 3, 0755, 20, &q) == EBADF);

	b.n = 0;
	wqid(&b, P9_QTSYMLINK, 0, 56);
	set_reply(17, &b);
	assert(p9_symlink(&pm, &dfid, "ln", 2, "../target", 20, &q) == 0);
	w.n = 0;
	w32(&w, 2);
	wstr(&w, "ln");
	wstr(&w, "../target");
	w32(&w, 20);
	sent_is(16, &w);
	assert(q.type == P9_QTSYMLINK && q.path == 56);
	assert(p9_symlink(&pm, &nofid, "ln", 2, "t", 20, &q) == EBADF);

	set_reply(71, NULL);
	assert(p9_link(&pm, &dfid, &fid, "hard", 4) == 0);
	w.n = 0;
	w32(&w, 2);
	w32(&w, 3);
	wstr(&w, "hard");
	sent_is(70, &w);
	assert(p9_link(&pm, &dfid, &nofid, "hard", 4) == EBADF);
	assert(p9_link(&pm, &nofid, &fid, "hard", 4) == EBADF);

	b.n = 0;
	wstr(&b, "../target");
	set_reply(23, &b);
	assert(p9_readlink(&pm, &fid, link, sizeof(link), &len) == 0);
	assert(len == 9 && memcmp(link, "../target", 9) == 0);
	w.n = 0;
	w32(&w, 3);
	sent_is(22, &w);
	/* Cut to the buffer, not NUL-terminated. */
	memset(link, 0, sizeof(link));
	assert(p9_readlink(&pm, &fid, link, 4, &len) == 0);
	assert(len == 4 && memcmp(link, "../t", 4) == 0 && link[4] == 0);
	/* A target longer than its reply. */
	b.n = 0;
	w16(&b, 40);
	set_reply(23, &b);
	assert(p9_readlink(&pm, &fid, link, sizeof(link), &len) == EIO);
	assert(len == 0);
	assert(p9_readlink(&pm, &nofid, link, sizeof(link), &len) == EBADF);

	set_reply(77, NULL);
	assert(p9_unlinkat(&pm, &dfid, "gone", 4, P9_AT_REMOVEDIR) == 0);
	w.n = 0;
	w32(&w, 2);
	wstr(&w, "gone");
	w32(&w, P9_AT_REMOVEDIR);
	sent_is(76, &w);
	set_rlerror(39);
	assert(p9_unlinkat(&pm, &dfid, "gone", 4, P9_AT_REMOVEDIR) == ENOTEMPTY);
	assert(p9_unlinkat(&pm, &nofid, "gone", 4, 0) == EBADF);

	set_reply(75, NULL);
	assert(p9_renameat(&pm, &dfid, "a", 1, &fid, "bb", 2) == 0);
	w.n = 0;
	w32(&w, 2);
	wstr(&w, "a");
	w32(&w, 3);
	wstr(&w, "bb");
	sent_is(74, &w);
	assert(p9_renameat(&pm, &dfid, "a", 1, &nofid, "bb", 2) == EBADF);
	assert(p9_renameat(&pm, &nofid, "a", 1, &fid, "bb", 2) == EBADF);
	FREE();
}

static void
test_statfs_fsync(void)
{
	struct p9_statfs sf;
	u_int32_t fid = 1, nofid = P9_NOFID;
	BODY(w);
	BODY(b);

	reset();
	w32(&b, 0x01021997);
	w32(&b, 4096);
	w64(&b, 100);
	w64(&b, 50);
	w64(&b, 40);
	w64(&b, 1000);
	w64(&b, 500);
	w64(&b, 0x1122334455667788ULL);
	w32(&b, 255);
	set_reply(9, &b);
	assert(p9_statfs(&pm, &fid, &sf) == 0);
	w32(&w, 1);
	sent_is(8, &w);
	assert(sf.type == 0x01021997 && sf.bsize == 4096);
	assert(sf.blocks == 100 && sf.bfree == 50 && sf.bavail == 40);
	assert(sf.files == 1000 && sf.ffree == 500);
	assert(sf.fsid == 0x1122334455667788ULL && sf.namelen == 255);
	b.n -= 1;
	set_reply(9, &b);
	assert(p9_statfs(&pm, &fid, &sf) == EIO);
	assert(p9_statfs(&pm, &nofid, &sf) == EBADF);

	set_reply(51, NULL);
	assert(p9_fsync(&pm, &fid) == 0);
	w.n = 0;
	w32(&w, 1);
	w32(&w, 0);
	sent_is(50, &w);
	assert(p9_fsync(&pm, &nofid) == EBADF);
	FREE();
}

/* Replies that are not what they claim to be, and a device that goes away. */
static void
test_bad_replies(void)
{
	u_int32_t fid = 1;
	BODY(b);

	reset();
	/* Shorter than a header. */
	reply_len = 5;
	assert(p9_fsync(&pm, &fid) == EIO);
	/* A size below the header's. */
	set_reply(51, NULL);
	reply[0] = 6;
	assert(p9_fsync(&pm, &fid) == EIO);
	/* A size beyond what the device delivered. */
	set_reply(51, NULL);
	reply[0] = 8;
	assert(p9_fsync(&pm, &fid) == EIO);
	/* The wrong reply. */
	set_reply(121, NULL);
	assert(p9_fsync(&pm, &fid) == EIO);
	/* An Rlerror without its errno. */
	set_reply(7, NULL);
	assert(p9_fsync(&pm, &fid) == EIO);
	/* The size, not the device's length, ends the reply: trailing bytes are not read. */
	w32(&b, 9);
	set_reply(117, &b);
	reply_len += 9;
	memcpy(reply + 11, "123456789", 9);
	{
		u_int8_t data[16];
		u_int32_t got;

		assert(p9_read(&pm, &fid, 0, 16, data, &got) == EIO);
	}

	/* The device has gone: this call and every one after fail, without a message. */
	rpc_err = ENXIO;
	assert(p9_fsync(&pm, &fid) == ENXIO);
	assert(pm.pm_dead == 1);
	rpc_err = ENXIO;
	assert(p9_fsync(&pm, &fid) == ENXIO);
	n_rpc = 0;
	rpc_err = 0;
	set_reply(51, NULL);
	assert(p9_fsync(&pm, &fid) == ENXIO);
	assert(p9_clunk(&pm, 7) == ENXIO);
	assert(n_rpc == 0);
	FREE();

	/* Any other device error is passed on, and the mount lives. */
	reset();
	rpc_err = EINTR;
	assert(p9_fsync(&pm, &fid) == EINTR);
	assert(pm.pm_dead == 0);
	FREE();
}

/* Another thread holds the channel: the call sleeps for it, and wakes the next one after. */
static void
test_channel(void)
{
	u_int32_t fid = 1;

	reset();
	set_reply(51, NULL);
	pm.pm_chan = 1;
	assert(p9_fsync(&pm, &fid) == 0);
	assert(n_sleep == 1 && n_rpc == 1);
	/* It asked to be woken, so it wakes whoever comes next. */
	assert(n_wakeup == 1);
	assert(pm.pm_chanwant == 0);
	FREE();

	/* Uncontended: no sleep, no wakeup. */
	assert(p9_fsync(&pm, &fid) == 0);
	assert(n_sleep == 1 && n_wakeup == 1);
}

int
main(void)
{
	test_errno();
	test_fids();
	test_version();
	test_attach();
	test_walk();
	test_clunk();
	test_open_create();
	test_getattr_setattr();
	test_read_write();
	test_namespace();
	test_statfs_fsync();
	test_bad_replies();
	test_channel();
	free(pm.pm_fidmap);
	puts("test_p9fs_proto: ok");
	return 0;
}
