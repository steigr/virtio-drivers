#
# What every AIX virtio driver's Makefile includes after setting OBJDIR: the
# kernel extension CFLAGS for gcc, the import list from the running kernel, and
# the transport layer (split rings, virtio-pci, string functions) compiled into
# $(OBJDIR).  AIX make: no pattern rules, so each object has its own.
#
VIRTIO	= ../virtio
CC	= gcc
LD	= ld
# 64-bit kernel extension: no floating point or vector registers, no stack
# protector or unwind tables, nothing from libc.  libcsys's string functions
# are kutil.c's.
KCFLAGS	= -maix64 -O2 -D_KERNEL -D__64BIT_KERNEL -D_AIX -ffreestanding \
	  -fno-stack-protector -fno-asynchronous-unwind-tables -fno-exceptions \
	  -mno-altivec -mno-vsx -msoft-float -Wall -Wno-unused-parameter \
	  -I. -I$(VIRTIO)
UCFLAGS	= -maix64 -O2 -Wall -I. -I$(VIRTIO)
# The installed programs (methods run by cfgmgr as root, mount_9p) need only AIX's own
# libraries: no search of gcc's or the Toolbox's directories.
ULDFLAGS = -Wl,-blibpath:/usr/lib:/lib
KLDFLAGS = -b64 -bM:SRE -bI:$(OBJDIR)/kernex.exp
TRANS	= $(OBJDIR)/virtq.o $(OBJDIR)/virtio_pci.o $(OBJDIR)/kutil.o
VIRTIO_HDRS = $(VIRTIO)/virtio_bus.h $(VIRTIO)/virtq.h $(VIRTIO)/virtio_dds.h \
	  $(VIRTIO)/kutil.h

$(OBJDIR)/kernex.exp: $(VIRTIO)/mkkernex.sh
	mkdir -p $(OBJDIR)
	sh $(VIRTIO)/mkkernex.sh $@

$(OBJDIR)/virtq.o: $(VIRTIO)/virtq.c $(VIRTIO_HDRS)
	mkdir -p $(OBJDIR)
	$(CC) $(KCFLAGS) -c -o $@ $(VIRTIO)/virtq.c

$(OBJDIR)/virtio_pci.o: $(VIRTIO)/virtio_pci.c $(VIRTIO_HDRS)
	mkdir -p $(OBJDIR)
	$(CC) $(KCFLAGS) -c -o $@ $(VIRTIO)/virtio_pci.c

$(OBJDIR)/kutil.o: $(VIRTIO)/kutil.c $(VIRTIO_HDRS)
	mkdir -p $(OBJDIR)
	$(CC) $(KCFLAGS) -c -o $@ $(VIRTIO)/kutil.c

$(OBJDIR)/cfgvirtio.o: $(VIRTIO)/cfgvirtio.c $(VIRTIO)/cfgvirtio.h $(VIRTIO)/virtio_dds.h
	mkdir -p $(OBJDIR)
	$(CC) $(UCFLAGS) -c -o $@ $(VIRTIO)/cfgvirtio.c
