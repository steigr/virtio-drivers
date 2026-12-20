# Host tests: the drivers' code that runs without a kernel, built for the build host with the
# sanitizers and warnings as errors, and run. CI (.forgejo/workflows/ci.yml) runs them with
# COVERAGE=1 and collects the coverage with gcovr.
#
#   make -C tests              build and run every host test
#   make -C tests COVERAGE=1   the same, instrumented for gcov (GCC); then, from the root,
#                              gcovr --root . --exclude 'tests/' --exclude '.*/tests/' --txt
#   make -C tests clean
#
# What runs:
#
#   irix/virtio/tests          the split rings (virtq.c), by their own Makefile
#   irix/virtio_9p/tests       the 9P2000.L client (p9.c), by their own Makefile
#   irix/virtio_serial         virtio_serial.c as it is, against stand-ins for the IRIX kernel
#                              (irix/shim, irix/kernel.c) and a fake virtio-serial device
#   macos/virtio_9p            p9fs_proto.c, the kext's 9P2000.L client, against stand-ins for
#                              the xnu headers (macos/shim) and a fake transport
#   aix/virtio_9p              the AIX copy of the 9P2000.L client (aix/virtio_9p/p9.c), with
#                              AIX's errno numbers; and aix/virtio/virtq.c under the IRIX rings' test
#
# The tests here live outside irix/, macos/ and aix/ so that changing them does not start the guest
# workflows, which build and publish a driver on every change to its directory.

ROOT	:= $(abspath ..)
TESTS	:= $(ROOT)/tests
CC	?= cc
CFLAGS	?= -std=c99 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined
ifeq ($(COVERAGE),1)
# Absolute source paths in the notes, so that gcovr finds the sources of the tests built by
# the per-driver Makefiles, which compile relative paths; -O0 so that every line counts.
CFLAGS	+= --coverage -fprofile-abs-path -O0
endif
OUT	?= $(ROOT)/build/host

IRIX_CPPFLAGS	= -I$(TESTS)/irix/shim -I$(ROOT)/irix/virtio
MACOS_CPPFLAGS	= -D_DEFAULT_SOURCE -I$(TESTS)/macos/shim -I$(ROOT)/macos/virtio_9p

test: irix-virtio irix-virtio_9p irix-virtio_serial macos-virtio_9p aix-virtio aix-virtio_9p

irix-virtio:
	$(MAKE) -C $(ROOT)/irix/virtio/tests test CC="$(CC)" CFLAGS="$(CFLAGS)" OUT="$(OUT)"

irix-virtio_9p:
	$(MAKE) -C $(ROOT)/irix/virtio_9p/tests test CC="$(CC)" CFLAGS="$(CFLAGS)" OUT="$(OUT)"

irix-virtio_serial: $(OUT)/test_virtio_serial
	$(OUT)/test_virtio_serial

macos-virtio_9p: $(OUT)/test_p9fs_proto
	$(OUT)/test_p9fs_proto

# The driver is compiled on its own: its kernel entry points have the DDI's prototypes, whose
# parameters it does not all use (MIPSpro's -woff 1174 in irix/virtio/virtio.mk).
$(OUT)/virtio_serial.o: $(ROOT)/irix/virtio_serial/virtio_serial.c $(ROOT)/irix/virtio_serial/virtio_serial.h \
		$(ROOT)/irix/virtio/virtq.h $(ROOT)/irix/virtio/virtio_bus.h $(TESTS)/irix/shim/irix_kernel.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -Wno-unused-parameter $(IRIX_CPPFLAGS) -c -o $@ $(ROOT)/irix/virtio_serial/virtio_serial.c

$(OUT)/test_virtio_serial: $(OUT)/virtio_serial.o $(TESTS)/irix/virtio_serial/test_virtio_serial.c \
		$(TESTS)/irix/kernel.c $(ROOT)/irix/virtio/virtq.c $(TESTS)/irix/shim/irix_kernel.h
	$(CC) $(CFLAGS) $(IRIX_CPPFLAGS) -I$(ROOT)/irix/virtio_serial -o $@ $(OUT)/virtio_serial.o \
		$(TESTS)/irix/virtio_serial/test_virtio_serial.c $(TESTS)/irix/kernel.c $(ROOT)/irix/virtio/virtq.c

$(OUT)/test_p9fs_proto: $(TESTS)/macos/virtio_9p/test_p9fs_proto.c $(ROOT)/macos/virtio_9p/p9fs_proto.c \
		$(ROOT)/macos/virtio_9p/p9fs.h $(ROOT)/macos/virtio_9p/p9_transport.h $(TESTS)/macos/shim/xnu.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(MACOS_CPPFLAGS) -o $@ $(TESTS)/macos/virtio_9p/test_p9fs_proto.c \
		$(ROOT)/macos/virtio_9p/p9fs_proto.c

# The AIX rings are the IRIX ones without cache maintenance: the IRIX test, against them.
aix-virtio: $(OUT)/test_virtq_aix
	$(OUT)/test_virtq_aix

$(OUT)/test_virtq_aix: $(ROOT)/irix/virtio/tests/test_virtq.c $(ROOT)/aix/virtio/virtq.c $(ROOT)/aix/virtio/virtq.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -I$(ROOT)/aix/virtio -o $@ $(ROOT)/irix/virtio/tests/test_virtq.c $(ROOT)/aix/virtio/virtq.c

aix-virtio_9p: $(OUT)/test_p9_aix
	$(OUT)/test_p9_aix

$(OUT)/test_p9_aix: $(TESTS)/aix/virtio_9p/test_p9.c $(ROOT)/aix/virtio_9p/p9.c $(ROOT)/aix/virtio_9p/p9.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -I$(ROOT)/aix/virtio_9p -o $@ $(TESTS)/aix/virtio_9p/test_p9.c $(ROOT)/aix/virtio_9p/p9.c

clean:
	rm -rf $(OUT)

.PHONY: test irix-virtio irix-virtio_9p irix-virtio_serial macos-virtio_9p aix-virtio aix-virtio_9p clean
