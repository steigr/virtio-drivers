/*
 * The virtio drivers' Configure and Unconfigure methods' common part: see
 * cfgvirtio.h.
 *
 * The interrupt: AIX's own resolver (busresolve) gives a level to the
 * adapters it knows, and refuses this one, so the level comes from the
 * adapter's intr_level attribute.  "auto" is how QEMU's pseries machine wires
 * INTx: the PHBs' LSIs start at 0x1200 (vmstat -i shows the VIO devices' at
 * 0x1100), four to a PHB, and INTA of the device in slot s is LSI (s mod 4).
 * "none" polls.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cf.h>
#include <odmi.h>
#include <sys/cfgdb.h>
#include <sys/cfgodm.h>
#include <sys/intr.h>
#include <sys/ioacc.h>

#include "cfgvirtio.h"

/* QEMU's SPAPR_IRQ_PCI_LSI: the XICS base 0x1000, then 0x200 past it. */
#define QEMU_PCI_LSI_BASE	0x1200
#define PCI_NUM_PINS		4

void
cfgv_fail(struct cfgv *cv, int code, const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "%s: ", cv->cv_lname[0] != 0 ? cv->cv_lname : "virtio");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	odm_terminate();
	exit(code);
}

void
cfgv_start(struct cfgv *cv, int argc, char **argv)
{
	const char *me, *lname = 0;
	char crit[64];
	void *r;
	int c, n;

	memset(cv, 0, sizeof(*cv));
	me = strrchr(argv[0], '/') != 0 ? strrchr(argv[0], '/') + 1 : argv[0];
	cv->cv_ucfg = strncmp(me, "ucfg", 4) == 0;
	while ((c = getopt(argc, argv, "l:12")) != EOF) {
		switch (c) {
		case 'l':
			lname = optarg;
			break;
		case '1':
			cv->cv_phase = 1;
			break;
		case '2':
			cv->cv_phase = 2;
			break;
		default:
			cfgv_fail(cv, E_ARGS, "usage: %s -l name", me);
		}
	}
	if (lname == 0 || strlen(lname) >= sizeof(cv->cv_lname))
		cfgv_fail(cv, E_LNAME, "no device name");
	strcpy(cv->cv_lname, lname);
	for (n = (int)strlen(lname); n > 0 && lname[n - 1] >= '0' &&
	    lname[n - 1] <= '9'; n--)
		;
	cv->cv_unit = atoi(lname + n);

	if (odm_initialize() < 0)
		cfgv_fail(cv, E_ODMINIT, "odm_initialize failed");
	(void)odm_set_path("/etc/objrepos");
	if (get_cudv(cv->cv_lname, &cv->cv_cudv) != 0)
		cfgv_fail(cv, E_NOCuDv, "no such device");
	snprintf(crit, sizeof(crit), "uniquetype = '%s'", cv->cv_cudv.PdDvLn_Lvalue);
	r = odm_get_first(PdDv_CLASS, crit, &cv->cv_pddv);
	if (r == 0 || r == (void *)-1)
		cfgv_fail(cv, E_NOPdDv, "no predefined device %s",
		    cv->cv_cudv.PdDvLn_Lvalue);
}

/* An attribute's value, or the given default. */
static const char *
cfgv_attr(const char *lname, const char *attr, const char *dflt, char *buf,
    size_t len)
{
	struct CuAt *at;
	int n = 0;

	at = getattr((char *)lname, (char *)attr, 0, &n);
	if (at == 0 || n < 1)
		return dflt;
	snprintf(buf, len, "%s", at->value);
	free(at);
	return buf;
}

int
cfgv_dds(struct cfgv *cv)
{
	struct virtio_dds *d = &cv->cv_dds;
	char buf[256];
	const char *v;
	unsigned int slot;

	memset(d, 0, sizeof(*d));
	d->vd_version = VIRTIO_DDS_VERSION;
	snprintf(d->vd_name, sizeof(d->vd_name), "%s", cv->cv_lname);

	v = cfgv_attr(cv->cv_cudv.parent, "bus_id", 0, buf, sizeof(buf));
	if (v == 0)
		cfgv_fail(cv, E_NOATTR, "parent %s has no bus_id", cv->cv_cudv.parent);
	d->vd_bid = (unsigned int)strtoul(v, 0, 0);
	/* connwhere is the devfn, in decimal. */
	d->vd_devfn = (unsigned int)strtoul(cv->cv_cudv.connwhere, 0, 10);

	v = cfgv_attr(cv->cv_lname, "intr_priority", "3", buf, sizeof(buf));
	d->vd_intr_priority = (int)strtol(v, 0, 0);
	if (d->vd_intr_priority <= 0 || d->vd_intr_priority > INTCLASS3)
		d->vd_intr_priority = INTCLASS2;

	v = cfgv_attr(cv->cv_lname, "intr_level", "auto", buf, sizeof(buf));
	if (strcmp(v, "none") == 0) {
		d->vd_intr_level = -1;
	} else if (strcmp(v, "auto") == 0) {
		slot = d->vd_devfn >> 3;
		d->vd_intr_level = QEMU_PCI_LSI_BASE +
		    (int)BID_NUM(d->vd_bid) * PCI_NUM_PINS + (int)(slot % PCI_NUM_PINS);
	} else {
		d->vd_intr_level = (int)strtol(v, 0, 0);
	}
	return 0;
}

mid_t
cfgv_loadext(struct cfgv *cv, int load)
{
	mid_t kmid;

	kmid = loadext(cv->cv_pddv.DvDr, load ? TRUE : FALSE, FALSE);
	if (load && kmid == 0)
		cfgv_fail(cv, E_LOADEXT, "cannot load /usr/lib/drivers/%s",
		    cv->cv_pddv.DvDr);
	return kmid;
}

int
cfgv_status(struct cfgv *cv, int status)
{
	cv->cv_cudv.status = (short)status;
	if (odm_change_obj(CuDv_CLASS, &cv->cv_cudv) < 0)
		cfgv_fail(cv, E_ODMUPDATE, "cannot update CuDv");
	return 0;
}

void
cfgv_done(struct cfgv *cv)
{
	odm_terminate();
	exit(E_OK);
}
