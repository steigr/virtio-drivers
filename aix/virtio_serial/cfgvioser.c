/*
 * Configure and Unconfigure method for virtio-serial adapters (vserN), one
 * program under two names: cfgvioser and ucfgvioser.
 *
 * Configure: load the driver, take a major number for it and 32 minors for
 * the adapter, hand the driver its dds, ask it for its ports, and make
 * /dev/vserNp<port> for each, with /dev/virtio-ports/<name> links for the named
 * ones.  Unconfigure undoes all of that but the device numbers, which stay
 * the adapter's as other drivers' do.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cf.h>
#include <odmi.h>
#include <sys/cfgdb.h>
#include <sys/cfgodm.h>
#include <sys/device.h>
#include <sys/stat.h>
#include <sys/sysconfig.h>
#include <sys/sysmacros.h>

#include "cfgvirtio.h"
#include "virtio_serial.h"

#define PORTS_DIR	"/dev/virtio-ports"

/* Remove this adapter's special files and the links that lead to them. */
static void
remove_nodes(struct cfgv *cv)
{
	char path[128], link[128], target[128];
	int i, n;

	for (i = 0; i < VIRTIO_SERIAL_MAX_PORTS; i++) {
		snprintf(path, sizeof(path), "/dev/%sp%d", cv->cv_lname, i);
		(void)unlink(path);
	}
	/* Links are named by the host; find ours by where they point. */
	{
		FILE *ls;
		char cmd[64], name[VIRTIO_SERIAL_NAME_MAX + 2];

		snprintf(cmd, sizeof(cmd), "ls %s 2>/dev/null", PORTS_DIR);
		if ((ls = popen(cmd, "r")) == 0)
			return;
		while (fgets(name, sizeof(name), ls) != 0) {
			name[strcspn(name, "\n")] = 0;
			snprintf(link, sizeof(link), "%s/%s", PORTS_DIR, name);
			n = (int)readlink(link, target, sizeof(target) - 1);
			if (n <= 0)
				continue;
			target[n] = 0;
			snprintf(path, sizeof(path), "/dev/%sp", cv->cv_lname);
			if (strncmp(target, path, strlen(path)) == 0)
				(void)unlink(link);
		}
		pclose(ls);
	}
}

static void
make_nodes(struct cfgv *cv, int major, int minor0,
    const struct virtio_serial_ports *vp)
{
	char path[128], link[160], name[VIRTIO_SERIAL_NAME_MAX];
	unsigned int i;
	char *c;

	remove_nodes(cv);
	(void)mkdir(PORTS_DIR, 0755);
	for (i = 0; i < vp->vp_nports && i < VIRTIO_SERIAL_MAX_PORTS; i++) {
		const struct virtio_serial_info *pi = &vp->vp_port[i];

		if (!(pi->vi_flags & VIRTIO_SERIAL_F_PRESENT))
			continue;
		snprintf(path, sizeof(path), "/dev/%sp%u", cv->cv_lname, i);
		if (mknod(path, S_IFCHR | 0660, makedev64(major, minor0 + (int)i)) != 0)
			cfgv_fail(cv, E_MKSPECIAL, "mknod %s: %s", path, strerror(errno));
		(void)chmod(path, 0660);
		if (pi->vi_name[0] == 0)
			continue;
		/* The name is one path component. */
		snprintf(name, sizeof(name), "%s", pi->vi_name);
		for (c = name; *c != 0; c++)
			if (*c == '/')
				*c = '_';
		snprintf(link, sizeof(link), "%s/%s", PORTS_DIR, name);
		(void)unlink(link);
		if (symlink(path, link) != 0)
			fprintf(stderr, "%s: symlink %s: %s\n", cv->cv_lname, link,
			    strerror(errno));
	}
}

static void
configure(struct cfgv *cv)
{
	struct cfg_dd dd;
	struct virtio_serial_ports vp;
	mid_t kmid;
	int major, *minors, count = 0;

	if (cv->cv_cudv.status == AVAILABLE)
		cfgv_done(cv);
	if (cv->cv_unit >= VIRTIO_SERIAL_MAX_UNITS)
		cfgv_fail(cv, E_INVATTR, "at most %d adapters", VIRTIO_SERIAL_MAX_UNITS);
	cfgv_dds(cv);
	kmid = cfgv_loadext(cv, 1);

	if ((major = genmajor(cv->cv_pddv.DvDr)) < 0) {
		cfgv_loadext(cv, 0);
		cfgv_fail(cv, E_MAJORNO, "no major number");
	}
	/* The adapter keeps its minors between configurations. */
	minors = getminor(major, &count, cv->cv_lname);
	if (minors == 0 || count < 1)
		minors = genminor(cv->cv_lname, major,
		    VIRTIO_SERIAL_MINOR(cv->cv_unit, 0), 32, 1, 32);
	if (minors == 0 || *minors != VIRTIO_SERIAL_MINOR(cv->cv_unit, 0)) {
		cfgv_loadext(cv, 0);
		cfgv_fail(cv, E_MINORNO, "minor numbers %d..%d are taken",
		    VIRTIO_SERIAL_MINOR(cv->cv_unit, 0),
		    VIRTIO_SERIAL_MINOR(cv->cv_unit, 31));
	}

	memset(&dd, 0, sizeof(dd));
	dd.kmid = kmid;
	dd.devno = makedev64(major, VIRTIO_SERIAL_MINOR(cv->cv_unit, 0));
	dd.cmd = CFG_INIT;
	dd.ddsptr = (caddr_t)&cv->cv_dds;
	dd.ddslen = sizeof(cv->cv_dds);
	if (sysconfig(SYS_CFGDD, &dd, sizeof(dd)) != 0) {
		int e = errno;

		cfgv_loadext(cv, 0);
		cfgv_fail(cv, E_CFGINIT, "the driver did not attach: %s", strerror(e));
	}

	memset(&vp, 0, sizeof(vp));
	dd.cmd = CFG_QVPD;
	dd.ddsptr = (caddr_t)&vp;
	dd.ddslen = sizeof(vp);
	if (sysconfig(SYS_CFGDD, &dd, sizeof(dd)) != 0)
		fprintf(stderr, "%s: no port list: %s\n", cv->cv_lname, strerror(errno));
	else
		make_nodes(cv, major, VIRTIO_SERIAL_MINOR(cv->cv_unit, 0), &vp);
	cfgv_status(cv, AVAILABLE);
	cfgv_done(cv);
}

static void
unconfigure(struct cfgv *cv)
{
	struct cfg_dd dd;
	mid_t kmid;
	int major;

	if (cv->cv_cudv.status != AVAILABLE)
		cfgv_done(cv);
	if ((major = genmajor(cv->cv_pddv.DvDr)) < 0)
		cfgv_fail(cv, E_MAJORNO, "no major number");
	kmid = loadext(cv->cv_pddv.DvDr, FALSE, TRUE);	/* query: no load */
	memset(&dd, 0, sizeof(dd));
	dd.kmid = kmid;
	dd.devno = makedev64(major, VIRTIO_SERIAL_MINOR(cv->cv_unit, 0));
	dd.cmd = CFG_TERM;
	if (kmid != 0 && sysconfig(SYS_CFGDD, &dd, sizeof(dd)) != 0)
		cfgv_fail(cv, errno == EBUSY ? E_BUSY : E_CFGTERM,
		    "the driver did not detach: %s", strerror(errno));
	remove_nodes(cv);
	if (kmid != 0)
		(void)cfgv_loadext(cv, 0);
	cfgv_status(cv, DEFINED);
	cfgv_done(cv);
}

int
main(int argc, char **argv)
{
	struct cfgv cv;

	cfgv_start(&cv, argc, argv);
	if (cv.cv_ucfg)
		unconfigure(&cv);
	else
		configure(&cv);
	return 0;
}
