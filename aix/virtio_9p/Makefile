#
# virtio_9p for AIX 7, with gcc from the AIX Toolbox and AIX make:
#   make             $(OBJDIR)/virtio9p (the filesystem), cfgvio9p, ucfgvio9p, mount_9p, p9test
#   make install     the extension, the methods and the ODM definitions; then cfgmgr
#   make uninstall   undo install (rmdev -dl v9p0 first)
#
OBJDIR	= /tmp/virtio_9p.obj
DRIVER	= virtio9p
DESTDRV	= /usr/lib/drivers/pci
DESTMETH = /usr/lib/methods

# The first target is make's default; the included rules come after it.
all: alltargets

include ../virtio/virtio.mk

OBJS	= $(OBJDIR)/p9.o $(OBJDIR)/virtio_9p_dev.o $(OBJDIR)/virtio_9p_vfs.o \
	  $(OBJDIR)/virtio_9p_vnops.o $(OBJDIR)/virtio_9p_vm.o
HDRS	= p9.h virtio_9p.h virtio_9p_impl.h $(VIRTIO_HDRS)

alltargets: $(OBJDIR)/$(DRIVER) $(OBJDIR)/cfgvio9p $(OBJDIR)/ucfgvio9p \
	  $(OBJDIR)/mount_9p $(OBJDIR)/p9test

$(OBJDIR)/p9.o: p9.c p9.h
	mkdir -p $(OBJDIR)
	$(CC) $(KCFLAGS) -c -o $@ p9.c

$(OBJDIR)/virtio_9p_dev.o: virtio_9p_dev.c $(HDRS)
	mkdir -p $(OBJDIR)
	$(CC) $(KCFLAGS) -c -o $@ virtio_9p_dev.c

$(OBJDIR)/virtio_9p_vfs.o: virtio_9p_vfs.c $(HDRS)
	mkdir -p $(OBJDIR)
	$(CC) $(KCFLAGS) -c -o $@ virtio_9p_vfs.c

$(OBJDIR)/virtio_9p_vnops.o: virtio_9p_vnops.c $(HDRS)
	mkdir -p $(OBJDIR)
	$(CC) $(KCFLAGS) -c -o $@ virtio_9p_vnops.c

$(OBJDIR)/virtio_9p_vm.o: virtio_9p_vm.c $(HDRS)
	mkdir -p $(OBJDIR)
	$(CC) $(KCFLAGS) -c -o $@ virtio_9p_vm.c

$(OBJDIR)/$(DRIVER): $(OBJS) $(TRANS) $(OBJDIR)/kernex.exp
	$(LD) $(KLDFLAGS) -e virtio_9p_config -o $@ $(OBJS) $(TRANS)

$(OBJDIR)/cfgvio9p.o: cfgvio9p.c virtio_9p.h $(VIRTIO)/cfgvirtio.h $(VIRTIO)/virtio_dds.h
	mkdir -p $(OBJDIR)
	$(CC) $(UCFLAGS) -c -o $@ cfgvio9p.c

$(OBJDIR)/cfgvio9p: $(OBJDIR)/cfgvio9p.o $(OBJDIR)/cfgvirtio.o
	$(CC) -maix64 $(ULDFLAGS) -o $@ $(OBJDIR)/cfgvio9p.o $(OBJDIR)/cfgvirtio.o -lcfg -lodm

$(OBJDIR)/ucfgvio9p: $(OBJDIR)/cfgvio9p
	cp $(OBJDIR)/cfgvio9p $@

$(OBJDIR)/mount_9p: mount_9p.c virtio_9p.h
	mkdir -p $(OBJDIR)
	$(CC) $(UCFLAGS) $(ULDFLAGS) -o $@ mount_9p.c

$(OBJDIR)/p9test: tests/p9test.c
	mkdir -p $(OBJDIR)
	$(CC) $(UCFLAGS) -o $@ tests/p9test.c

install: all
	cp $(OBJDIR)/$(DRIVER) $(DESTDRV)/$(DRIVER)
	chmod 644 $(DESTDRV)/$(DRIVER)
	cp $(OBJDIR)/cfgvio9p $(OBJDIR)/ucfgvio9p $(DESTMETH)/
	chmod 500 $(DESTMETH)/cfgvio9p $(DESTMETH)/ucfgvio9p
	cp $(OBJDIR)/mount_9p /usr/sbin/mount_9p
	chmod 755 /usr/sbin/mount_9p
	sh ../virtio/odm.sh delete virtio_9p.add
	odmadd virtio_9p.add

uninstall:
	sh ../virtio/odm.sh delete virtio_9p.add
	rm -f $(DESTDRV)/$(DRIVER) $(DESTMETH)/cfgvio9p $(DESTMETH)/ucfgvio9p /usr/sbin/mount_9p

clean:
	rm -rf $(OBJDIR)
