CC      = clang
CFLAGS  = -O2 -Wall -Wextra -std=c11
LDFLAGS = -framework IOKit -framework CoreFoundation -lpthread

SWIFTC  = swiftc
APP_DIR = build/MacAndroidTether.app
ENGINE  = build/rndis_tether

.PHONY: all engine app test install clean

all: engine app

engine: $(ENGINE)

$(ENGINE): engine/rndis_tether.c
	@mkdir -p build
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

app: engine app/MacAndroidTetherApp.swift app/Info.plist scripts/make_icon.swift
	@mkdir -p $(APP_DIR)/Contents/MacOS $(APP_DIR)/Contents/Resources
	swift scripts/make_icon.swift $(APP_DIR)/Contents/Resources/AppIcon.icns
	$(SWIFTC) -O -parse-as-library -target arm64-apple-macosx13.0 \
		app/MacAndroidTetherApp.swift \
		-o $(APP_DIR)/Contents/MacOS/MacAndroidTether
	cp app/Info.plist $(APP_DIR)/Contents/Info.plist
	cp $(ENGINE) $(APP_DIR)/Contents/Resources/rndis_tether
	chmod +x $(APP_DIR)/Contents/Resources/rndis_tether
	@codesign --force --deep --sign - $(APP_DIR) >/dev/null 2>&1 || true
	@echo "Built $(APP_DIR)"

test: engine
	./$(ENGINE) --selftest
	@echo "--- USB scan ---"
	./$(ENGINE) --list

install: app
	./scripts/install.sh

clean:
	rm -rf build
