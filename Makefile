MODULE_NAME = ahci
C_CODE = main.c controller.c port.c requests.c disk.c cd.c
ASM_CODE =
CLEAN =
ALL_TARGETS =

LDOPTS = $(STAGING)/lib/libdevmgr.a
ALL_OBJS = $(STAGING)/lib/libdevmgr.a

include $(BUILD_HELPERS)/Makefile.user
