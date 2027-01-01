# Lab target only: FreeBSD 15.2 GENERIC amd64 with VIMAGE.
KMOD=qemu_accel
SRCS=qemu_accel.c
CFLAGS+=-DSMP -DVIMAGE
.include <bsd.kmod.mk>
