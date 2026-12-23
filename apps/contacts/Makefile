# apps/contacts/Makefile - Contacts, built as any app outside Kovalen is:
# with nothing from Kovalen but its app SDK (build/app-sdk.mk, made by
# Kovalen's `make app-sdk`; docs/APPS-SDK.md). Kovalen's own GNUmakefile
# calls it the same way, so the sample proves the SDK is enough.
#
#   make -C apps/contacts SDK=/abs/path/build/app-sdk.mk OUT=/abs/path/out
#
# makes OUT/contacts.kapp: app.conf, the program, and musl's licence
# notice (the program is linked with musl) as licenses/musl.txt.
# this folder (taken before the include, which changes MAKEFILE_LIST)
HERE    := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
SDK ?= ../../build/app-sdk.mk
include $(SDK)
OUT ?= build

SOURCES := main.c app.c model.c store.c selftest.c
OBJ     := $(OUT)/contacts-obj
PKG     := $(OUT)/contacts-pkg
OBJECTS := $(addprefix $(OBJ)/,$(SOURCES:.c=.o))

.PHONY: all
all: $(OUT)/contacts.kapp

$(OBJ)/%.o: $(HERE)%.c $(wildcard $(HERE)*.h) $(SDK) $(KOVALEN_MUSL_DEPS)
	@mkdir -p $(OBJ)
	@echo "  MUSLCC $< (Contacts)"
	@$(KOVALEN_MUSL_CC) -O2 -g -Wall -Wextra -Werror $(KOVALEN_MUSL_CFLAGS) -c $< -o $@

$(PKG)/contacts: $(OBJECTS) $(KOVALEN_MUSL_DEPS)
	@mkdir -p $(PKG)/licenses
	@echo "  LD   $@"
	@$(KOVALEN_MUSL_CC) -o $@.full $(OBJECTS) $(KOVALEN_MUSL_LIBS)
	@strip --strip-debug -o $@ $@.full
	@rm -f $@.full

$(OUT)/contacts.kapp: $(PKG)/contacts $(HERE)app.conf $(MUSL_COPYRIGHT)
	@cp $(HERE)app.conf $(PKG)/app.conf
	@cp $(MUSL_COPYRIGHT) $(PKG)/licenses/musl.txt
	@echo "  KAPP $@"
	@$(KOVALEN_MAKE_KAPP) $(PKG) $@
