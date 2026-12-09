BINDIR?=	/usr/local/sbin
KMODDIR?=	/boot/modules

.PHONY: all module tools clean install uninstall

all: module tools

module:
	${MAKE} -C kmod

tools:
	${MAKE} -C tools

clean:
	${MAKE} -C kmod clean
	${MAKE} -C tools clean

install: all
	install -d "${DESTDIR}${BINDIR}"
	install -m 0555 tools/mount_namefs "${DESTDIR}${BINDIR}/mount_namefs"
	install -d "${DESTDIR}${KMODDIR}"
	install -m 0555 kmod/namefs.ko "${DESTDIR}${KMODDIR}/namefs.ko"

uninstall:
	rm -f "${DESTDIR}${BINDIR}/mount_namefs" \
	    "${DESTDIR}${KMODDIR}/namefs.ko"
