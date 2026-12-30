PREFIX ?=	/usr/local
CC ?=		cc
CFLAGS ?=	-O2
CFLAGS +=	-Wall -Wextra -Werror
LDFLAGS ?=
LDLIBS ?=	-lssl -lcrypto
OUTDIR ?=	.

BIN =		libexec/fetch-api
SCRIPTS =	bin/daemonless \
		libexec/banner \
		libexec/cli \
		libexec/cli-exec \
		libexec/fetch \
		libexec/healthz \
		libexec/ports-build \
		libexec/usermod

all: $(BIN)

$(BIN): libexec/fetch-api.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ libexec/fetch-api.c $(LDLIBS)

install: $(BIN)
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/libexec/daemonless
	install -m 755 bin/daemonless $(DESTDIR)$(PREFIX)/bin/daemonless
	install -s -m 755 $(BIN) $(DESTDIR)$(PREFIX)/libexec/daemonless/fetch-api
	for f in banner cli cli-exec fetch healthz ports-build usermod; do \
	    install -m 755 "libexec/$$f" "$(DESTDIR)$(PREFIX)/libexec/daemonless/$$f" || exit 1; \
	done
	ln -sf ../libexec/daemonless/cli $(DESTDIR)$(PREFIX)/bin/daemonless-cli
	ln -sf ../libexec/daemonless/ports-build $(DESTDIR)$(PREFIX)/bin/ports-build

pkg: $(BIN)
	sh pkg/build.sh "$(OUTDIR)"

lint:
	for f in $(SCRIPTS) pkg/build.sh tests/test-unit.sh tests/test-container.sh; do \
	    sh -n "$$f" || exit 1; \
	done

test-unit: $(BIN)
	sh tests/test-unit.sh

test:
	doas podman run --rm -v $(.CURDIR):/src:ro --entrypoint /bin/sh \
	    ghcr.io/daemonless/base-core:15-latest -c 'pkg update -q && \
	    pkg install -qy FreeBSD-clang FreeBSD-clibs-dev FreeBSD-toolchain \
	    FreeBSD-runtime-dev FreeBSD-openssl-dev FreeBSD-bmake >/dev/null && \
	    cp -R /src /tmp/daemonless-tools && cd /tmp/daemonless-tools && \
	    make clean pkg OUTDIR=/tmp && \
	    ver=$$(cat VERSION) && pkg add "/tmp/daemonless-tools-$${ver}.pkg" && \
	    rm -f "/tmp/daemonless-tools-$${ver}.pkg" && \
	    pkg check -s daemonless-tools && \
	    sh tests/test-container.sh'

clean:
	rm -f $(BIN)

.PHONY: all install pkg lint test-unit test clean
