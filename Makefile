#
# bizhub215-app: printer application for the KONICA MINOLTA bizhub 215.
#
#   make            build build/bizhub215.app
#   make install    install for the current user (no administrator rights needed)
#   make uninstall  remove it again
#   make test       developer checks that need the copier connected
#

VERSION		= 1.0.0
BUILD		= build
PAPPL_DIR	= $(BUILD)/pappl-1.4.12
OPENSSL		:= $(shell brew --prefix openssl@3 2>/dev/null || echo /opt/homebrew/opt/openssl@3)

APP		= $(BUILD)/bizhub215.app
EXE		= $(APP)/Contents/MacOS/bizhub215-app

ARCH		= -arch arm64 -mmacosx-version-min=27.0
CFLAGS		= $(ARCH) -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations \
		  -I$(PAPPL_DIR) -Isrc -DKM_VERSION=\"$(VERSION)\"
OBJCFLAGS	= $(CFLAGS) -fobjc-arc
LIBS		= $(PAPPL_DIR)/pappl/libpappl.a $(OPENSSL)/lib/libssl.a $(OPENSSL)/lib/libcrypto.a \
		  -lcups -lz -lpthread \
		  -framework AppKit -framework CoreFoundation -framework SystemConfiguration \
		  -framework Foundation -framework IOKit -framework IOUSBHost \
		  -framework CoreGraphics -framework ImageIO -framework UniformTypeIdentifiers \
		  -framework ServiceManagement

OBJS		= $(BUILD)/main.o $(BUILD)/driver.o $(BUILD)/escl.o $(BUILD)/scanner.o \
		  $(BUILD)/usbio.o $(BUILD)/imageout.o $(BUILD)/login.o $(BUILD)/jbig.o $(BUILD)/jbig_ar.o

PREFIX		= $(HOME)/Applications

all: $(APP)

$(PAPPL_DIR)/pappl/libpappl.a:
	sh scripts/build-pappl.sh $(BUILD)

$(BUILD)/%.o: src/%.c $(PAPPL_DIR)/pappl/libpappl.a src/*.h
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/%.o: src/%.m src/*.h
	$(CC) $(OBJCFLAGS) -c -o $@ $<

$(BUILD)/jbig.o: vendor/jbigkit/jbig.c
	$(CC) $(ARCH) -O2 -w -c -o $@ $<

$(BUILD)/jbig_ar.o: vendor/jbigkit/jbig_ar.c
	$(CC) $(ARCH) -O2 -w -c -o $@ $<

$(APP): $(OBJS) packaging/Info.plist packaging/local.bizhub215.app.plist packaging/AppIcon.icns
	mkdir -p $(APP)/Contents/MacOS $(APP)/Contents/Resources $(APP)/Contents/Library/LaunchAgents
	$(CC) $(ARCH) -o $(EXE) $(OBJS) $(LIBS)
	sed 's/@VERSION@/$(VERSION)/g' packaging/Info.plist >$(APP)/Contents/Info.plist
	cp LICENSE packaging/AppIcon.icns packaging/icons/printer-*.png $(APP)/Contents/Resources/
	cp packaging/local.bizhub215.app.plist $(APP)/Contents/Library/LaunchAgents/
	codesign --force --sign - --options runtime --timestamp=none $(APP)
	touch $(APP)	# new bundle date, so Finder refreshes its cached icon
	@echo "Built $(APP)"

install: $(APP)
	sh scripts/install.sh "$(APP)" "$(PREFIX)"

uninstall:
	sh scripts/uninstall.sh "$(PREFIX)"

test: $(BUILD)/usbtest $(BUILD)/scantest
	$(BUILD)/usbtest
	$(BUILD)/scantest 150 gray platen $(BUILD)/test-scan.pgm

$(BUILD)/usbtest: tools/usbtest.c src/usbio.m
	$(CC) $(OBJCFLAGS) -o $@ $^ -framework Foundation -framework IOKit -framework IOUSBHost

$(BUILD)/scantest: tools/scantest.c src/scanner.c src/usbio.m
	$(CC) $(OBJCFLAGS) -o $@ $^ -framework Foundation -framework IOKit -framework IOUSBHost

clean:
	rm -rf $(APP) $(BUILD)/*.o $(BUILD)/usbtest $(BUILD)/scantest

distclean:
	rm -rf $(BUILD)

.PHONY: all install uninstall test clean distclean
