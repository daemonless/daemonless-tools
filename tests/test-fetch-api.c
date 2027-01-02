/*
 * Unit tests for fetch-api header parsing and HTTP/1.1 chunked decoding.
 */

#define main fetch_api_main
#include "../libexec/fetch-api.c"
#undef main

static int pass_cnt = 0;
static int fail_cnt = 0;

static void
check(int cond, const char *name)
{
	if (cond) {
		pass_cnt++;
		printf("ok: %s\n", name);
	} else {
		fail_cnt++;
		fprintf(stderr, "FAIL: %s\n", name);
	}
}

static int
run_chunked(const char *input, size_t input_len, char *out_buf, size_t out_cap, size_t *out_len)
{
	struct ssl_reader sr;
	memset(&sr, 0, sizeof(sr));
	sr.ssl = NULL;
	sr.init = input;
	sr.init_len = input_len;

	FILE *f = tmpfile();
	if (f == NULL)
		return (-99);

	int rc = decode_chunked(&sr, f);
	if (out_buf != NULL && out_len != NULL) {
		rewind(f);
		size_t n = fread(out_buf, 1, out_cap - 1, f);
		out_buf[n] = '\0';
		*out_len = n;
	}
	fclose(f);
	return (rc);
}

int
main(void)
{
	char val[128];
	char out[65536];
	size_t out_len = 0;

	/* hdr_val: last header before \r\n\r\n preserved with body[2] = '\0' */
	char raw1[] = "HTTP/1.1 200 OK\r\nX-Foo: bar\r\nContent-Length: 42\r\n\r\n{}";
	char *b1 = strstr(raw1, "\r\n\r\n");
	b1[2] = '\0';
	check(hdr_val(raw1, "Content-Length", val, sizeof(val)) && strcmp(val, "42") == 0,
	    "hdr_val finds Content-Length as last header");
	check(hdr_val(raw1, "x-foo", val, sizeof(val)) && strcmp(val, "bar") == 0,
	    "hdr_val is case-insensitive");
	check(!hdr_val(raw1, "HTTP/1.1", val, sizeof(val)),
	    "hdr_val skips status line");

	/* hdr_val: Transfer-Encoding as sole/last header */
	char raw2[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n";
	char *b2 = strstr(raw2, "\r\n\r\n");
	b2[2] = '\0';
	check(hdr_val(raw2, "Transfer-Encoding", val, sizeof(val)) && strcasecmp(val, "chunked") == 0,
	    "hdr_val finds Transfer-Encoding as last header");

	/* decode_chunked: single + multi-chunk + extensions + trailers */
	const char *c_ok =
	    "5;ext=1\r\nhello\r\n"
	    "1\r\n \r\n"
	    "0A ; foo=bar\r\nworld12345\r\n"
	    "0\r\n"
	    "X-Trailer: done\r\n"
	    "\r\n";
	int rc = run_chunked(c_ok, strlen(c_ok), out, sizeof(out), &out_len);
	check(rc == 0 && out_len == 16 && strcmp(out, "hello world12345") == 0,
	    "decode_chunked decodes multi-chunk with extensions and trailers");

	/* decode_chunked: empty body (0\r\n\r\n) */
	const char *c_empty = "0\r\n\r\n";
	rc = run_chunked(c_empty, strlen(c_empty), out, sizeof(out), &out_len);
	check(rc == 0 && out_len == 0, "decode_chunked handles empty 0-chunk body");

	/* decode_chunked: large payload > 16 KiB across buffer sizes */
	char big_chunked[40000];
	char big_expected[24000];
	memset(big_expected, 'A', sizeof(big_expected));
	int n1 = snprintf(big_chunked, sizeof(big_chunked), "%x\r\n", 18000);
	memcpy(big_chunked + n1, big_expected, 18000);
	int n2 = snprintf(big_chunked + n1 + 18000, sizeof(big_chunked) - (size_t)(n1 + 18000),
	    "\r\n%x\r\n", 6000);
	memcpy(big_chunked + n1 + 18000 + n2, big_expected + 18000, 6000);
	int n3 = snprintf(big_chunked + n1 + 18000 + n2 + 6000,
	    sizeof(big_chunked) - (size_t)(n1 + 18000 + n2 + 6000), "\r\n0\r\n\r\n");
	size_t big_len = (size_t)(n1 + 18000 + n2 + 6000 + n3);
	rc = run_chunked(big_chunked, big_len, out, sizeof(out), &out_len);
	check(rc == 0 && out_len == 24000 && memcmp(out, big_expected, 24000) == 0,
	    "decode_chunked handles >16 KiB multi-chunk body");

	/* decode_chunked: truncated mid-chunk data */
	const char *c_trunc_data = "a\r\nhello";
	rc = run_chunked(c_trunc_data, strlen(c_trunc_data), NULL, 0, NULL);
	check(rc == -1, "decode_chunked rejects truncated chunk payload");

	/* decode_chunked: missing terminating 0-chunk */
	const char *c_no_end = "5\r\nhello\r\n";
	rc = run_chunked(c_no_end, strlen(c_no_end), NULL, 0, NULL);
	check(rc == -1, "decode_chunked rejects missing 0-chunk terminator");

	/* decode_chunked: missing final CRLF after 0-chunk */
	const char *c_no_crlf = "5\r\nhello\r\n0\r\n";
	rc = run_chunked(c_no_crlf, strlen(c_no_crlf), NULL, 0, NULL);
	check(rc == -1, "decode_chunked rejects missing final CRLF");

	/* decode_chunked: malformed chunk sizes */
	check(run_chunked("xyz\r\n", 5, NULL, 0, NULL) == -1,
	    "decode_chunked rejects non-hex chunk size");
	check(run_chunked("-1\r\n", 4, NULL, 0, NULL) == -1,
	    "decode_chunked rejects negative chunk size");
	check(run_chunked("0x5\r\nhello\r\n0\r\n\r\n", 17, NULL, 0, NULL) == -1,
	    "decode_chunked rejects 0x-prefixed chunk size");
	check(run_chunked("5\r\nhelloXX0\r\n\r\n", 15, NULL, 0, NULL) == -1,
	    "decode_chunked rejects missing CRLF after chunk payload");

	printf("fetch-api C unit tests: %d passed, %d failed\n", pass_cnt, fail_cnt);
	return (fail_cnt == 0 ? 0 : 1);
}
