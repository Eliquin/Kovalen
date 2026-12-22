# apps/c-template/Makefile - the C app template, built with nothing from
# Kovalen but its app SDK (docs/APPS-SDK.md "Apps in C on Kovalen UI"):
#
#   make -C apps/c-template SDK=/abs/path/build/app-sdk.mk OUT=/abs/path/out
#
# makes OUT/c-template.kapp. For your app: change APP (and app.conf's name
# and program lines), and list your .c files in SOURCES.
APP     := c-template
SOURCES := main.c

# this folder (taken before the include, which changes MAKEFILE_LIST)
HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
SDK ?= ../../build/app-sdk.mk
include $(SDK)
OUT ?= build

OBJ     := $(OUT)/$(APP)-obj
PKG     := $(OUT)/$(APP)-pkg
OBJECTS := $(addprefix $(OBJ)/,$(SOURCES:.c=.o))

.PHONY: all
all: $(OUT)/$(APP).kapp

$(OBJ)/%.o: $(HERE)%.c $(wildcard $(HERE)*.h) $(SDK) $(KOVALEN_MUSL_DEPS)
	@mkdir -p $(OBJ)
	@echo "  MUSLCC $< ($(APP))"
	@$(KOVALEN_MUSL_CC) -O2 -g -Wall -Wextra -Werror $(KOVALEN_MUSL_CFLAGS) -c $< -o $@

# the program (linked with musl, so the package carries musl's notice)
$(PKG)/$(APP): $(OBJECTS) $(KOVALEN_MUSL_DEPS)
	@mkdir -p $(PKG)/licenses
	@echo "  LD   $@"
	@$(KOVALEN_MUSL_CC) -o $@.full $(OBJECTS) $(KOVALEN_MUSL_LIBS)
	@strip --strip-debug -o $@ $@.full
	@rm -f $@.full

$(OUT)/$(APP).kapp: $(PKG)/$(APP) $(HERE)app.conf $(MUSL_COPYRIGHT)
	@cp $(HERE)app.conf $(PKG)/app.conf
	@cp $(MUSL_COPYRIGHT) $(PKG)/licenses/musl.txt
	@echo "  KAPP $@"
	@$(KOVALEN_MAKE_KAPP) $(PKG) $@
