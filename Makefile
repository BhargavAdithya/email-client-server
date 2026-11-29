CC       ?= gcc
CFLAGS   ?= -std=c11 -O2 -Wall -Wextra
CPPFLAGS += -D_GNU_SOURCE -Icommon

COMMON = common/util.c common/net.c
SERVER = server/main.c server/store.c server/smtp.c server/pop3.c server/imap.c
CLIENT = client/main.c client/http.c client/api.c client/proto.c client/mime.c

.PHONY: all server client clean

all: bin/mailserver bin/mailclient

server: bin/mailserver
client: bin/mailclient

bin/mailserver: $(SERVER) $(COMMON) server/server.h common/util.h common/net.h
	@mkdir -p bin
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(SERVER) $(COMMON)

bin/mailclient: $(CLIENT) $(COMMON) client/client.h common/util.h common/net.h
	@mkdir -p bin
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ $(CLIENT) $(COMMON)

clean:
	rm -rf bin
