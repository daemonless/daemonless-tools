/*
 * fetch-api: minimal authenticated HTTPS GET helper for https://api.github.com/
 *
 * Why this exists:
 *   - We don't want curl (~10.6 MiB with deps) in every daemonless base image.
 *   - FreeBSD base fetch(1)/libfetch has no -H custom header flag and only
 *     sends HTTP_AUTH/.netrc after a 401 challenge, which api.github.com never
 *     returns on public endpoints (it serves 200 against the 60/hr IP quota,
 *     then 403 Forbidden).
 *   - Linking against FreeBSD base libssl/libcrypto keeps this binary ~15 KiB
 *     with zero non-base dependencies.
 *
 * Security invariants:
 *   - Reads token only from /run/secrets/github_token (or GITHUB_TOKEN env).
 *   - Sends Authorization ONLY to https://api.github.com/ (port 443).
 *   - Rejects CR/LF/NUL/control bytes in token, URL, and redirect Location.
 *   - Verifies TLS >= 1.2 with SNI + SSL_set1_host hostname check.
 *   - Strips Authorization and execs /usr/bin/fetch on any cross-host redirect
 *     or non-API URL; refuses http:// downgrade redirects.
 *
 * Exit codes:
 *   0  - success
 *   75 - transient error (network/timeout/429/5xx; safe for caller to retry)
 *   1  - permanent error (usage/401/403/404/TLS verify/invalid input)
 */

#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#define API_HOST     "api.github.com"
#define API_ORIGIN   "https://api.github.com"
#define API_PREFIX   "https://api.github.com/"
#define SECRET_PATH  "/run/secrets/github_token"
#define CA_SYSTEM    "/etc/ssl/cert.pem"
#define CA_FALLBACK  "/usr/local/share/certs/ca-root-nss.crt"
#define USER_AGENT   "daemonless-fetch/0.1.2"
#define MAX_HDR      32768
#define MAX_HOPS     5
#define EX_TEMPFAIL  75

static void __attribute__((noreturn))
die(int code, const char *msg)
{
	fprintf(stderr, "daemonless fetch: %s\n", msg);
	exit(code);
}

static int
has_ctl(const char *s)
{
	for (; *s != '\0'; s++) {
		unsigned char c = (unsigned char)*s;
		if (c < 0x20 || c == 0x7f)
			return (1);
	}
	return (0);
}

static void
exec_fetch(const char *out_path, const char *url)
{
	char *argv[6];

	argv[0] = (char *)"fetch";
	argv[1] = (char *)"-q";
	argv[2] = (char *)"-o";
	argv[3] = (char *)(out_path != NULL ? out_path : "-");
	argv[4] = (char *)url;
	argv[5] = NULL;
	execv("/usr/bin/fetch", argv);
	die(1, "execv /usr/bin/fetch failed");
}

static int
load_token(char *buf, size_t cap)
{
	const char *secret_path = getenv("DAEMONLESS_GITHUB_TOKEN_FILE");
	const char *src = NULL;
	char raw[4096];
	FILE *f;

	if (secret_path == NULL || *secret_path == '\0')
		secret_path = SECRET_PATH;

	f = fopen(secret_path, "r");
	if (f != NULL) {
		size_t n = fread(raw, 1, sizeof(raw) - 1, f);
		if (ferror(f)) {
			fclose(f);
			die(1, "failed reading github_token secret");
		}
		fclose(f);
		raw[n] = '\0';
		src = raw;
	} else {
		src = getenv("GITHUB_TOKEN");
	}

	if (src == NULL)
		return (0);

	while (*src != '\0' && isspace((unsigned char)*src))
		src++;
	size_t len = strlen(src);
	while (len > 0 && isspace((unsigned char)src[len - 1]))
		len--;
	if (len == 0)
		return (0);
	if (len >= cap)
		die(1, "github_token too large");

	memcpy(buf, src, len);
	buf[len] = '\0';
	if (has_ctl(buf))
		die(1, "invalid control character in github_token");
	return (1);
}

static int
dial_tcp(const char *host)
{
	struct addrinfo hints, *res = NULL, *ai;
	struct timeval tv;
	char last_ip[NI_MAXHOST] = "?";
	int fd = -1, err, last_errno = 0;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_ADDRCONFIG;

	err = getaddrinfo(host, "443", &hints, &res);
	if (err != 0) {
		fprintf(stderr, "daemonless fetch: DNS failed for %s: %s\n",
		    host, gai_strerror(err));
		exit(EX_TEMPFAIL);
	}

	tv.tv_sec = 30;
	tv.tv_usec = 0;

	for (ai = res; ai != NULL; ai = ai->ai_next) {
		if (getnameinfo(ai->ai_addr, ai->ai_addrlen,
		    last_ip, sizeof(last_ip), NULL, 0, NI_NUMERICHOST) != 0)
			snprintf(last_ip, sizeof(last_ip), "?");

		fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (fd < 0) {
			last_errno = errno;
			continue;
		}
		(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
			break;
		last_errno = errno;
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);

	if (fd < 0) {
		fprintf(stderr,
		    "daemonless fetch: TCP connect to %s:443 (%s) failed: %s\n",
		    host, last_ip,
		    last_errno != 0 ? strerror(last_errno) : "no addresses");
		exit(EX_TEMPFAIL);
	}
	return (fd);
}

static int
hdr_val(const char *hdrs, const char *name, char *out, size_t cap)
{
	size_t nlen = strlen(name);
	const char *p = strstr(hdrs, "\r\n");

	if (p == NULL)
		return (0);
	p += 2;

	while (*p != '\0') {
		const char *eol = strstr(p, "\r\n");
		if (eol == NULL)
			break;
		if ((size_t)(eol - p) > nlen + 1 &&
		    strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
			const char *v = p + nlen + 1;
			while (v < eol && (*v == ' ' || *v == '\t'))
				v++;
			size_t vlen = (size_t)(eol - v);
			while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t'))
				vlen--;
			if (vlen >= cap)
				vlen = cap - 1;
			memcpy(out, v, vlen);
			out[vlen] = '\0';
			return (1);
		}
		p = eol + 2;
	}
	return (0);
}

static int
extract_api_path(const char *url, char *path, size_t cap)
{
	const char *rest;

	if (strcmp(url, API_ORIGIN) == 0) {
		rest = "";
	} else if (strncmp(url, API_PREFIX, strlen(API_PREFIX)) == 0) {
		rest = url + strlen(API_PREFIX);
	} else {
		return (0);
	}

	int n = snprintf(path, cap, "/%s", rest);
	if (n <= 0 || (size_t)n >= cap)
		die(1, "URL path too long");
	char *frag = strchr(path, '#');
	if (frag != NULL)
		*frag = '\0';
	return (1);
}

struct ssl_reader {
	SSL *ssl;
	const char *init;
	size_t init_len;
	size_t init_pos;
	char buf[16384];
	size_t buf_len;
	size_t buf_pos;
	int eof;
	int err;
};

static int
sr_refill(struct ssl_reader *r)
{
	if (r->eof || r->err)
		return (0);
	if (r->ssl == NULL) {
		r->eof = 1;
		return (0);
	}
	for (;;) {
		errno = 0;
		int n = SSL_read(r->ssl, r->buf, (int)sizeof(r->buf));
		if (n > 0) {
			r->buf_pos = 0;
			r->buf_len = (size_t)n;
			return (1);
		}
		int se = SSL_get_error(r->ssl, n);
		if (se == SSL_ERROR_WANT_READ || se == SSL_ERROR_WANT_WRITE)
			continue;
		if (se == SSL_ERROR_SYSCALL && errno == EINTR)
			continue;
		if (se == SSL_ERROR_ZERO_RETURN)
			r->eof = 1;
		else
			r->err = 1;
		return (0);
	}
}

static int
sr_getc(struct ssl_reader *r)
{
	if (r->init_pos < r->init_len)
		return ((unsigned char)r->init[r->init_pos++]);
	if (r->buf_pos < r->buf_len)
		return ((unsigned char)r->buf[r->buf_pos++]);
	if (!sr_refill(r))
		return (-1);
	return ((unsigned char)r->buf[r->buf_pos++]);
}

static size_t
sr_read(struct ssl_reader *r, char *dst, size_t max)
{
	if (max == 0)
		return (0);
	if (r->init_pos < r->init_len) {
		size_t avail = r->init_len - r->init_pos;
		size_t take = avail < max ? avail : max;
		memcpy(dst, r->init + r->init_pos, take);
		r->init_pos += take;
		return (take);
	}
	if (r->buf_pos < r->buf_len) {
		size_t avail = r->buf_len - r->buf_pos;
		size_t take = avail < max ? avail : max;
		memcpy(dst, r->buf + r->buf_pos, take);
		r->buf_pos += take;
		return (take);
	}
	if (!sr_refill(r))
		return (0);
	size_t avail = r->buf_len - r->buf_pos;
	size_t take = avail < max ? avail : max;
	memcpy(dst, r->buf + r->buf_pos, take);
	r->buf_pos += take;
	return (take);
}

static int
sr_readline(struct ssl_reader *r, char *line, size_t cap)
{
	size_t len = 0;

	for (;;) {
		int c = sr_getc(r);
		if (c < 0 || c == '\0')
			return (0);
		if (c == '\r') {
			int lf = sr_getc(r);
			if (lf != '\n')
				return (0);
			line[len] = '\0';
			return (1);
		}
		if (c == '\n')
			return (0);
		if (len + 1 >= cap)
			return (0);
		line[len++] = (char)c;
	}
}

/*
 * Decode RFC 9112 Transfer-Encoding: chunked body from r into out.
 * Returns 0 on clean terminating 0-chunk + trailers, -1 on truncated or
 * malformed framing, -2 on local fwrite failure.
 */
static int
decode_chunked(struct ssl_reader *r, FILE *out)
{
	char line[4096];

	for (;;) {
		if (!sr_readline(r, line, sizeof(line)))
			return (-1);

		char *semi = strchr(line, ';');
		if (semi != NULL)
			*semi = '\0';
		char *p = line;
		while (*p == ' ' || *p == '\t')
			p++;
		size_t len = strlen(p);
		while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t'))
			p[--len] = '\0';
		if (len == 0)
			return (-1);
		for (size_t i = 0; i < len; i++) {
			if (!isxdigit((unsigned char)p[i]))
				return (-1);
		}

		errno = 0;
		char *end = NULL;
		unsigned long long csize = strtoull(p, &end, 16);
		if (errno != 0 || end == p || *end != '\0')
			return (-1);

		if (csize == 0) {
			int trailers = 0;
			for (;;) {
				if (!sr_readline(r, line, sizeof(line)))
					return (-1);
				if (line[0] == '\0')
					return (0);
				if (++trailers > 64)
					return (-1);
			}
		}

		unsigned long long rem = csize;
		char buf[16384];
		while (rem > 0) {
			size_t want = rem < sizeof(buf) ? (size_t)rem : sizeof(buf);
			size_t got = sr_read(r, buf, want);
			if (got == 0)
				return (-1);
			if (fwrite(buf, 1, got, out) != got)
				return (-2);
			rem -= got;
		}

		int c1 = sr_getc(r);
		int c2 = sr_getc(r);
		if (c1 != '\r' || c2 != '\n')
			return (-1);
	}
}

int
main(int argc, char **argv)
{
	const char *out_path = NULL;
	int ch;

	while ((ch = getopt(argc, argv, "qo:")) != -1) {
		switch (ch) {
		case 'q':
			break;
		case 'o':
			out_path = optarg;
			break;
		default:
			die(1, "usage: fetch-api [-q] [-o file] <url>");
		}
	}
	if (optind + 1 != argc)
		die(1, "usage: fetch-api [-q] [-o file] <url>");

	const char *url = argv[optind];
	if (has_ctl(url))
		die(1, "invalid control character in URL");

	char path[4096];
	if (!extract_api_path(url, path, sizeof(path)))
		exec_fetch(out_path, url);

	char token[4096];
	memset(token, 0, sizeof(token));
	int have_token = load_token(token, sizeof(token));

	SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
	if (ctx == NULL)
		die(1, "SSL_CTX_new failed");
	if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1)
		die(1, "SSL_CTX_set_min_proto_version failed");
	SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY);

	if (access(CA_SYSTEM, R_OK) == 0) {
		if (SSL_CTX_set_default_verify_paths(ctx) != 1)
			die(1, "failed to load default CA paths");
	} else if (SSL_CTX_load_verify_locations(ctx, CA_FALLBACK, NULL) != 1) {
		die(1, "failed to load CA bundle");
	}
	SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);

	for (int hop = 0; hop < MAX_HOPS; hop++) {
		int fd = dial_tcp(API_HOST);
		SSL *ssl = SSL_new(ctx);
		if (ssl == NULL) {
			close(fd);
			die(1, "SSL_new failed");
		}
		if (SSL_set_tlsext_host_name(ssl, API_HOST) != 1 ||
		    SSL_set1_host(ssl, API_HOST) != 1) {
			SSL_free(ssl);
			close(fd);
			die(1, "failed to configure TLS hostname verification");
		}
		SSL_set_fd(ssl, fd);

		if (SSL_connect(ssl) != 1) {
			long vr = SSL_get_verify_result(ssl);
			ERR_print_errors_fp(stderr);
			SSL_free(ssl);
			close(fd);
			if (vr != X509_V_OK)
				die(1, "TLS certificate verification failed");
			die(EX_TEMPFAIL, "TLS handshake failed");
		}

		char req[8192];
		int rlen = snprintf(req, sizeof(req),
		    "GET %s HTTP/1.1\r\n"
		    "Host: %s\r\n"
		    "User-Agent: %s\r\n"
		    "Accept: application/vnd.github+json\r\n"
		    "X-GitHub-Api-Version: 2022-11-28\r\n"
		    "%s%s%s"
		    "Connection: close\r\n\r\n",
		    path, API_HOST, USER_AGENT,
		    have_token ? "Authorization: Bearer " : "",
		    have_token ? token : "",
		    have_token ? "\r\n" : "");
		if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
			SSL_free(ssl);
			close(fd);
			die(1, "HTTP request too large");
		}

		size_t sent = 0;
		while (sent < (size_t)rlen) {
			errno = 0;
			int w = SSL_write(ssl, req + sent, (int)((size_t)rlen - sent));
			if (w <= 0) {
				int se = SSL_get_error(ssl, w);
				if (se == SSL_ERROR_WANT_READ || se == SSL_ERROR_WANT_WRITE ||
				    (se == SSL_ERROR_SYSCALL && errno == EINTR))
					continue;
				SSL_free(ssl);
				close(fd);
				die(EX_TEMPFAIL, "TLS write failed");
			}
			sent += (size_t)w;
		}

		char hbuf[MAX_HDR + 1];
		size_t hlen = 0;
		char *body = NULL;
		while (hlen < MAX_HDR) {
			errno = 0;
			int n = SSL_read(ssl, hbuf + hlen, (int)(MAX_HDR - hlen));
			if (n <= 0) {
				int se = SSL_get_error(ssl, n);
				if (se == SSL_ERROR_WANT_READ || se == SSL_ERROR_WANT_WRITE ||
				    (se == SSL_ERROR_SYSCALL && errno == EINTR))
					continue;
				break;
			}
			hlen += (size_t)n;
			hbuf[hlen] = '\0';
			body = strstr(hbuf, "\r\n\r\n");
			if (body != NULL)
				break;
		}
		if (body == NULL) {
			SSL_free(ssl);
			close(fd);
			die(EX_TEMPFAIL, "incomplete or oversized HTTP response headers");
		}

		/* Keep the final header's \r\n intact for hdr_val(). */
		body[2] = '\0';
		body += 4;
		size_t body_len = hlen - (size_t)(body - hbuf);

		int status = 0;
		if (sscanf(hbuf, "HTTP/%*d.%*d %d", &status) != 1) {
			SSL_free(ssl);
			close(fd);
			die(1, "malformed HTTP status line");
		}

		if (status == 301 || status == 302 || status == 307 || status == 308) {
			char loc[4096];
			if (!hdr_val(hbuf, "Location", loc, sizeof(loc)) || has_ctl(loc)) {
				SSL_shutdown(ssl);
				SSL_free(ssl);
				close(fd);
				die(1, "invalid redirect Location header");
			}
			SSL_shutdown(ssl);
			SSL_free(ssl);
			close(fd);

			if (loc[0] == '/') {
				int n = snprintf(path, sizeof(path), "%s", loc);
				if (n <= 0 || (size_t)n >= sizeof(path))
					die(1, "redirect path too long");
				char *frag = strchr(path, '#');
				if (frag != NULL)
					*frag = '\0';
				continue;
			}
			if (extract_api_path(loc, path, sizeof(path)))
				continue;
			if (strncmp(loc, "https://", 8) != 0)
				die(1, "refusing non-HTTPS redirect");
			SSL_CTX_free(ctx);
			exec_fetch(out_path, loc);
		}

		if (status != 200) {
			char rem[64] = "?";
			char lim[64] = "?";
			(void)hdr_val(hbuf, "X-RateLimit-Remaining", rem, sizeof(rem));
			(void)hdr_val(hbuf, "X-RateLimit-Limit", lim, sizeof(lim));
			fprintf(stderr,
			    "daemonless fetch: HTTP %d from %s%s (token=%s, rate=%s/%s)\n",
			    status, API_HOST, path, have_token ? "yes" : "no", rem, lim);
			SSL_shutdown(ssl);
			SSL_free(ssl);
			close(fd);
			SSL_CTX_free(ctx);
			if (status == 429 || status >= 500)
				return (EX_TEMPFAIL);
			return (1);
		}

		int is_chunked = 0;
		char te[128];
		if (hdr_val(hbuf, "Transfer-Encoding", te, sizeof(te))) {
			if (strcasecmp(te, "chunked") != 0) {
				SSL_shutdown(ssl);
				SSL_free(ssl);
				close(fd);
				SSL_CTX_free(ctx);
				die(1, "unsupported Transfer-Encoding");
			}
			is_chunked = 1;
		}

		long long expected_len = -1;
		if (!is_chunked) {
			char cl[64];
			if (hdr_val(hbuf, "Content-Length", cl, sizeof(cl))) {
				char *end = NULL;
				errno = 0;
				long long v = strtoll(cl, &end, 10);
				if (errno == 0 && end != cl && *end == '\0' && v >= 0)
					expected_len = v;
			}
		}

		FILE *out = stdout;
		if (out_path != NULL && strcmp(out_path, "-") != 0) {
			out = fopen(out_path, "wb");
			if (out == NULL) {
				SSL_shutdown(ssl);
				SSL_free(ssl);
				close(fd);
				SSL_CTX_free(ctx);
				die(1, "cannot open output file");
			}
		}

		struct ssl_reader sr;
		memset(&sr, 0, sizeof(sr));
		sr.ssl = ssl;
		sr.init = body;
		sr.init_len = body_len;

		int body_fail_code = 0;
		const char *body_fail_msg = NULL;

		if (is_chunked) {
			int crc = decode_chunked(&sr, out);
			if (crc == -2) {
				body_fail_code = 1;
				body_fail_msg = "write failed";
			} else if (crc != 0) {
				body_fail_code = EX_TEMPFAIL;
				body_fail_msg = "truncated or invalid chunked HTTP response";
			}
		} else {
			char chunk[16384];
			size_t total = 0;
			while (expected_len < 0 || (long long)total < expected_len) {
				size_t want = sizeof(chunk);
				if (expected_len >= 0) {
					unsigned long long rem = (unsigned long long)expected_len - total;
					if (rem < want)
						want = (size_t)rem;
				}
				size_t got = sr_read(&sr, chunk, want);
				if (got == 0)
					break;
				if (fwrite(chunk, 1, got, out) != got) {
					body_fail_code = 1;
					body_fail_msg = "write failed";
					break;
				}
				total += got;
			}
			if (body_fail_msg == NULL) {
				if (expected_len >= 0 && (long long)total != expected_len) {
					body_fail_code = EX_TEMPFAIL;
					body_fail_msg = "truncated HTTP response body";
				} else if (expected_len < 0 && (!sr.eof || sr.err)) {
					body_fail_code = EX_TEMPFAIL;
					body_fail_msg = "TLS read interrupted";
				}
			}
		}

		if (body_fail_msg != NULL) {
			if (out != stdout)
				fclose(out);
			SSL_shutdown(ssl);
			SSL_free(ssl);
			close(fd);
			SSL_CTX_free(ctx);
			die(body_fail_code, body_fail_msg);
		}

		if (out != stdout && fclose(out) != 0) {
			SSL_shutdown(ssl);
			SSL_free(ssl);
			close(fd);
			SSL_CTX_free(ctx);
			die(1, "close failed");
		}
		if (out == stdout && fflush(stdout) != 0) {
			SSL_shutdown(ssl);
			SSL_free(ssl);
			close(fd);
			SSL_CTX_free(ctx);
			die(1, "flush failed");
		}

		SSL_shutdown(ssl);
		SSL_free(ssl);
		close(fd);
		SSL_CTX_free(ctx);
		return (0);
	}

	SSL_CTX_free(ctx);
	die(1, "too many redirects");
}
