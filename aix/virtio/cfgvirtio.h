/*
 * What the virtio drivers' Configure and Unconfigure methods share: reading
 * the adapter's ODM objects into a virtio_dds, loading its kernel extension,
 * and moving it between Defined and Available.
 */
#ifndef _CFGVIRTIO_H_
#define _CFGVIRTIO_H_

#include <sys/types.h>
#include <sys/cfgodm.h>
#include "virtio_dds.h"

struct cfgv {
	char		cv_lname[16];
	struct CuDv	cv_cudv;
	struct PdDv	cv_pddv;
	struct virtio_dds cv_dds;
	int		cv_unit;	/* the number in the name: vser0 is 0 */
	int		cv_ucfg;	/* run as the Unconfigure method */
	int		cv_phase;	/* -1 or -2 from cfgmgr; 0 at run time */
};

/* Parse the method's arguments and read the CuDv and PdDv.  Exits on error. */
void	cfgv_start(struct cfgv *cv, int argc, char **argv);

/* The dds from the ODM: the parent's bus_id, connwhere, the interrupt. */
int	cfgv_dds(struct cfgv *cv);

/* Load (load != 0) or unload the kernel extension DvDr names.  The kmid, or 0. */
mid_t	cfgv_loadext(struct cfgv *cv, int load);

/* Set the CuDv's status: AVAILABLE or DEFINED. */
int	cfgv_status(struct cfgv *cv, int status);

/* A message on stderr, which cfgmgr shows, and exit with code. */
void	cfgv_fail(struct cfgv *cv, int code, const char *fmt, ...);

void	cfgv_done(struct cfgv *cv);

#endif /* _CFGVIRTIO_H_ */
