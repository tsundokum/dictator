CC = gcc
CFLAGS = -O2 -Wall -Wextra $(shell pkg-config --cflags libevdev)
BACKEND_FLAGS = -DUSE_X11 -DUSE_EVDEV
LIBS = -lX11 -lasound -lcurl -lpthread $(shell pkg-config --libs libevdev)

CPPFLAGS += -I.build/clipboard $(shell pkg-config --cflags gio-unix-2.0 wayland-client)
LIBS += -lXt $(shell pkg-config --libs gio-unix-2.0 wayland-client)
PROTO_DIR := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
PROTOCOLS := ext-data-control-v1 wlr-data-control-unstable-v1 primary-selection-unstable-v1 xdg-shell
GEN := .build/clipboard
PROTO_OBJS := $(addprefix $(GEN)/,$(addsuffix .o,$(PROTOCOLS)))
CLIP_OBJS := $(addprefix $(GEN)/,clipboard.o x11.o wayland.o) $(PROTO_OBJS)

dictator: dictator.c clipboard/clipboard.h $(CLIP_OBJS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(BACKEND_FLAGS) -o $@ $< $(CLIP_OBJS) $(LIBS)

vpath %.xml clipboard/protocols $(PROTO_DIR)/unstable/primary-selection $(PROTO_DIR)/stable/xdg-shell

$(GEN):
	mkdir -p $@

$(GEN)/%.h: %.xml | $(GEN)
	wayland-scanner client-header $< $@

$(GEN)/%.c: %.xml | $(GEN)
	wayland-scanner private-code $< $@

$(GEN)/%.o: $(GEN)/%.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(GEN)/%.o: clipboard/%.c clipboard/clipboard.h | $(GEN)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(GEN)/wayland.o: $(addprefix $(GEN)/,$(addsuffix .h,$(PROTOCOLS)))

test_config test_audio test_e2e: %: %.c dictator.c clipboard/clipboard.h $(CLIP_OBJS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(BACKEND_FLAGS) -o $@ $< $(CLIP_OBJS) $(LIBS)

test_clipboard: test_clipboard.c clipboard/clipboard.h $(CLIP_OBJS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(CLIP_OBJS) $(LIBS)

test: test_config test_audio test_clipboard
	./test_config && ./test_audio && ./test_clipboard

$(GEN)/test-selection-owner: tests/x11_selection_owner.c | $(GEN)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< -lX11

test-clipboard-x11: dictator $(GEN)/test-selection-owner
	python3 tests/clipboard_x11.py

$(GEN)/test-recording: dictator.c clipboard/clipboard.h $(CLIP_OBJS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(BACKEND_FLAGS) -DDICTATOR_CONFIG_FILE='"dictator.conf"' -DDICTATOR_TEST_CA_FILE='"ca.pem"' -o $@ $< $(CLIP_OBJS) $(LIBS)

test-recording-x11: $(GEN)/test-recording
	dbus-run-session -- /usr/bin/python3 tests/recording_notifications.py $(abspath $<)

e2e: test_e2e
	./test_e2e

clean:
	rm -rf $(GEN)
	rm -f dictator test_config test_audio test_e2e test_clipboard

install: dictator
	sudo install -Dm755 dictator /usr/local/bin/dictator
	@mkdir -p ~/.config/dictator
	@if [ -f .env ] && [ ! -f ~/.config/dictator/.env ]; then \
		cp .env ~/.config/dictator/.env; \
		chmod 600 ~/.config/dictator/.env; \
		echo "Copied .env to ~/.config/dictator/.env"; \
	elif [ ! -f .env ]; then \
		echo "Warning: no .env file found. Create ~/.config/dictator/.env with GROQ=gsk_..."; \
	fi
	@mkdir -p ~/.config/systemd/user
	cp dictator.service ~/.config/systemd/user/dictator.service
	systemctl --user daemon-reload
	systemctl --user enable dictator.service
	@echo "Start with: systemctl --user start dictator.service"
	@echo ""
	@if [ "$$(echo $$XDG_SESSION_TYPE)" = "wayland" ]; then \
		command -v wl-copy  >/dev/null || echo "Warning: wl-copy not found — install wl-clipboard: sudo apt install wl-clipboard"; \
		command -v ydotool  >/dev/null || echo "Warning: ydotool not found — sudo apt install ydotool"; \
	else \
		command -v xclip   >/dev/null || echo "Warning: xclip not found — sudo apt install xclip"; \
		command -v xdotool >/dev/null || echo "Warning: xdotool not found — sudo apt install xdotool"; \
	fi

uninstall:
	-systemctl --user stop dictator.service
	-systemctl --user disable dictator.service
	rm -f ~/.config/systemd/user/dictator.service
	systemctl --user daemon-reload
	sudo rm -f /usr/local/bin/dictator
	@echo "Removed binary and service. ~/.config/dictator/ left intact (contains API key)."

.PHONY: clean test test-clipboard-x11 test-recording-x11 e2e install uninstall
