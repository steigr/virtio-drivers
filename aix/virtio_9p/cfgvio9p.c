/*
 * Configure and Unconfigure method for virtio-9p adapters (v9pN), one program
 * under two names: cfgvio9p and ucfgvio9p.
 *
 * Configure loads the filesystem's kernel extension and hands it the
 * adapter's dds; the extension attaches the device and registers the 9p gfs,
 * whose /etc/vfs line this method adds if it is missing.  Unconfigure detaches
 * the device (EBUSY while it is mounted) and unloads the extension.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cf.h>
#include <odmi.h>
#include <sys/cfgdb.h>
#include <sys/cfgodm.h>
#include <sys/device.h>
#include <sys/sysconfig.h>

#include "cfgvirtio.h"
#include "virtio_9p.h"

#define VFS_FILE	"/etc/vfs"

/* "9p <number> none none" in /etc/vfs, so that mount(1) knows the type. */
static void
vfs_entry(struct cfgv *cv)
{
	char line[256], name[64];
	FILE *f;

	if ((f = fopen(VFS_FILE, "r")) != 0) {
		while (fgets(line, sizeof(line), f) != 0) {
			if (sscanf(line, "%63s", name) == 1 &&
			    strcmp(name, VIRTIO_9P_NAME) == 0) {
				fclose(f);
				return;
			}
		}
		fclose(f);
	}
	if ((f = fopen(VFS_FILE, "a")) == 0) {
		fprintf(stderr, "%s: cannot add the 9p type to %s: %s\n",
		    cv->cv_lname, VFS_FILE, strerror(errno));
		return;
	}
	fprintf(f, "%-12s%-8d%-36snone\n", VIRTIO_9P_NAME, VIRTIO_9P_GFS, "none");
	fclose(f);
}

static void
configure(struct cfgv *cv)
{
	struct cfg_kmod km;
	struct virtio_9p_cfg cfg;
	mid_t kmid;

	if (cv->cv_cudv.status == AVAILABLE)
		cfgv_done(cv);
	cfgv_dds(cv);
	kmid = cfgv_loadext(cv, 1);
	memset(&cfg, 0, sizeof(cfg));
	cfg.c_dds = cv->cv_dds;
	memset(&km, 0, sizeof(km));
	km.kmid = kmid;
	km.cmd = CFG_INIT;
	km.mdiptr = (caddr_t)&cfg;
	km.mdilen = sizeof(cfg);
	if (sysconfig(SYS_CFGKMOD, &km, sizeof(km)) != 0) {
		int e = errno;

		cfgv_loadext(cv, 0);
		cfgv_fail(cv, E_CFGINIT, "the driver did not attach: %s", strerror(e));
	}
	vfs_entry(cv);
	cfgv_status(cv, AVAILABLE);
	cfgv_done(cv);
}

static void
unconfigure(struct cfgv *cv)
{
	struct cfg_kmod km;
	struct virtio_9p_cfg cfg;
	mid_t kmid;

	if (cv->cv_cudv.status != AVAILABLE)
		cfgv_done(cv);
	cfgv_dds(cv);
	kmid = loadext(cv->cv_pddv.DvDr, FALSE, TRUE);	/* query: no load */
	if (kmid != 0) {
		memset(&cfg, 0, sizeof(cfg));
		cfg.c_dds = cv->cv_dds;
		memset(&km, 0, sizeof(km));
		km.kmid = kmid;
		km.cmd = CFG_TERM;
		km.mdiptr = (caddr_t)&cfg;
		km.mdilen = sizeof(cfg);
		if (sysconfig(SYS_CFGKMOD, &km, sizeof(km)) != 0)
			cfgv_fail(cv, errno == EBUSY ? E_BUSY : E_CFGTERM,
			    "the driver did not detach: %s", strerror(errno));
		(void)cfgv_loadext(cv, 0);
	}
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
