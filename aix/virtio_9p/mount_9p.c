/*
 * Mount a virtio-9p share:
 *
 *	mount_9p [-o options] tag dir
 *
 * The tag is the one the device was configured with (lsattr shows none: see
 * the kernel log, or QEMU's mount_tag).  Options: ro; nosuid, a kernel flag
 * (nodev is always on); owners; aname=sub/dir.  AIX's mount(1) runs a
 * helper for a type it does not know, and the helper interface is IBM's own,
 * so this calls vmount(2) itself; umount(1) undoes it as for any filesystem.
 */
#include <sys/types.h>
#include <sys/vmount.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "virtio_9p.h"

static int
has_opt(const char *opts, const char *name)
{
	size_t n = strlen(name);
	const char *p = opts;

	while (*p != 0) {
		if (strncmp(p, name, n) == 0 && (p[n] == 0 || p[n] == ','))
			return 1;
		while (*p != 0 && *p != ',')
			p++;
		if (*p == ',')
			p++;
	}
	return 0;
}

/* Append a string to the vmount's data, word aligned, as entry idx. */
static size_t
put(struct vmount *v, size_t at, int idx, const char *s)
{
	size_t len = strlen(s) + 1;

	v->vmt_data[idx].vmt_off = (short)at;
	v->vmt_data[idx].vmt_size = (short)len;
	memcpy((char *)v + at, s, len);
	return (at + len + 3) & ~(size_t)3;
}

int
main(int argc, char **argv)
{
	const char *opts = "", *tag, *dir;
	char stub[1024], host[] = "-";
	struct vmount *v;
	size_t at, cap;
	int c;

	while ((c = getopt(argc, argv, "o:")) != EOF) {
		if (c != 'o') {
			fprintf(stderr, "usage: mount_9p [-o options] tag dir\n");
			return 2;
		}
		opts = optarg;
	}
	if (argc - optind != 2) {
		fprintf(stderr, "usage: mount_9p [-o options] tag dir\n");
		return 2;
	}
	tag = argv[optind];
	dir = argv[optind + 1];
	if (realpath(dir, stub) == 0) {
		perror(dir);
		return 1;
	}

	cap = sizeof(*v) + strlen(tag) + strlen(stub) + strlen(opts) + 64;
	if ((v = calloc(1, cap)) == 0) {
		perror("mount_9p");
		return 1;
	}
	v->vmt_revision = VMT_REVISION;
	v->vmt_gfstype = VIRTIO_9P_GFS;
	if (has_opt(opts, "ro"))
		v->vmt_flags |= MNT_READONLY;
	if (has_opt(opts, "nosuid"))
		v->vmt_flags |= MNT_NOSUID;
	if (has_opt(opts, "nodev"))
		v->vmt_flags |= MNT_NODEV;
	at = (sizeof(*v) + 3) & ~(size_t)3;
	at = put(v, at, VMT_OBJECT, tag);
	at = put(v, at, VMT_STUB, stub);
	at = put(v, at, VMT_HOST, host);
	at = put(v, at, VMT_HOSTNAME, host);
	at = put(v, at, VMT_ARGS, opts);
	v->vmt_length = (uint)at;
	if (vmount(v, (int)at) != 0) {
		fprintf(stderr, "mount_9p: %s on %s: %s\n", tag, stub, strerror(errno));
		return 1;
	}
	return 0;
}
