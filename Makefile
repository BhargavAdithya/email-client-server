CC       ?= gcc
CFLAGS   ?= -std=c11 -O2 -Wall -Wextra
CPPFLAGS += -D_GNU_SOURCE -Icommon

# common/: code used by both programs
COMMON  = common/util.c common/net.c common/log.c common/validate.c
CHDR    = common/util.h common/net.h common/log.h common/validate.h

SERVER  = server/main.c server/accounts.c server/store.c server/smtp.c server/pop3.c server/imap.c common/sha256.c
CLIENT  = client/main.c client/compose.c client/ui.c client/mailbox.c client/thread.c client/proto.c client/mime.c

.PHONY: all server client clean test

all: bin/mailserver bin/mailclient

server: bin/mailserver
client: bin/mailclient

bin/mailserver: $(SERVER) $(COMMON) server/server.h common/sha256.h $(CHDR)
	@mkdir -p bin
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(SERVER) $(COMMON)

bin/mailclient: $(CLIENT) $(COMMON) client/client.h $(CHDR)
	@mkdir -p bin
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(CLIENT) $(COMMON)

# Automated tests: starts its own server on spare ports in a temporary folder.
test: all
	python3 tests/test_inlook.py

clean:
	rm -rf bin
