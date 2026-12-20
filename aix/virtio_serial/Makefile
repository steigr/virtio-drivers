#
# virtio_serial for AIX 7, with gcc from the AIX Toolbox and AIX make:
#   make             $(OBJDIR)/virtioser (the driver), cfgvioser, ucfgvioser, vstest
#   make install     the driver, the methods and the ODM definitions; then cfgmgr
#   make uninstall   undo install (rmdev -dl vser0 first)
#
OBJDIR	= /tmp/virtio_serial.obj
DRIVER	= virtioser
DESTDRV	= /usr/lib/drivers/pci
DESTMETH = /usr/lib/methods

# The first target is make's default; the included rules come after it.
all: alltargets

include ../virtio/virtio.mk

alltargets: $(OBJDIR)/$(DRIVER) $(OBJDIR)/cfgvioser $(OBJDIR)/ucfgvioser $(OBJDIR)/vstest

$(OBJDIR)/virtio_serial.o: virtio_serial.c virtio_serial.h $(VIRTIO_HDRS)
	mkdir -p $(OBJDIR)
	$(CC) $(KCFLAGS) -c -o $@ virtio_serial.c

$(OBJDIR)/$(DRIVER): $(OBJDIR)/virtio_serial.o $(TRANS) $(OBJDIR)/kernex.exp
	$(LD) $(KLDFLAGS) -e vs_config -o $@ $(OBJDIR)/virtio_serial.o $(TRANS)

$(OBJDIR)/cfgvioser.o: cfgvioser.c virtio_serial.h $(VIRTIO)/cfgvirtio.h $(VIRTIO)/virtio_dds.h
	mkdir -p $(OBJDIR)
	$(CC) $(UCFLAGS) -c -o $@ cfgvioser.c

$(OBJDIR)/cfgvioser: $(OBJDIR)/cfgvioser.o $(OBJDIR)/cfgvirtio.o
	$(CC) -maix64 $(ULDFLAGS) -o $@ $(OBJDIR)/cfgvioser.o $(OBJDIR)/cfgvirtio.o -lcfg -lodm

$(OBJDIR)/ucfgvioser: $(OBJDIR)/cfgvioser
	cp $(OBJDIR)/cfgvioser $@

$(OBJDIR)/vstest: tests/vstest.c virtio_serial.h
	mkdir -p $(OBJDIR)
	$(CC) $(UCFLAGS) -o $@ tests/vstest.c

install: all
	cp $(OBJDIR)/$(DRIVER) $(DESTDRV)/$(DRIVER)
	chmod 644 $(DESTDRV)/$(DRIVER)
	cp $(OBJDIR)/cfgvioser $(OBJDIR)/ucfgvioser $(DESTMETH)/
	chmod 500 $(DESTMETH)/cfgvioser $(DESTMETH)/ucfgvioser
	sh ../virtio/odm.sh delete virtio_serial.add
	odmadd virtio_serial.add

uninstall:
	sh ../virtio/odm.sh delete virtio_serial.add
	rm -f $(DESTDRV)/$(DRIVER) $(DESTMETH)/cfgvioser $(DESTMETH)/ucfgvioser

clean:
	rm -rf $(OBJDIR)
