#include "http.h"
#include "mime.h"
#include "path.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                           \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            g_failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
        }                                                                     \
    } while (0)

#define CHECK_STR(actual, expected)                                           \
    do {                                                                      \
        g_checks++;                                                           \
        if (strcmp((actual), (expected)) != 0) {                              \
            g_failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: got \"%s\", want \"%s\"\n",          \
                    __FILE__, __LINE__, (actual), (expected));                \
        }                                                                     \
    } while (0)

#define CHECK_INT(actual, expected)                                           \
    do {                                                                      \
        long long a_ = (long long)(actual);                                   \
        long long e_ = (long long)(expected);                                 \
        g_checks++;                                                           \
        if (a_ != e_) {                                                       \
            g_failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: got %lld, want %lld\n", __FILE__,    \
                    __LINE__, a_, e_);                                        \
        }                                                                     \
    } while (0)

/* ------------------------------------------------------------------------- */

static void test_mime(void)
{
    CHECK_STR(mime_type_for_path("index.html"), "text/html");
    CHECK_STR(mime_type_for_path("a/b/page.HTM"), "text/html");
    CHECK_STR(mime_type_for_path("style.css"), "text/css");
    CHECK_STR(mime_type_for_path("app.js"), "text/javascript");
    CHECK_STR(mime_type_for_path("mod.mjs"), "text/javascript");
    CHECK_STR(mime_type_for_path("data.json"), "application/json");
    CHECK_STR(mime_type_for_path("readme.txt"), "text/plain");
    CHECK_STR(mime_type_for_path("README.MD"), "text/markdown");
    CHECK_STR(mime_type_for_path("feed.xml"), "application/xml");
    CHECK_STR(mime_type_for_path("logo.svg"), "image/svg+xml");
    CHECK_STR(mime_type_for_path("img.png"), "image/png");
    CHECK_STR(mime_type_for_path("photo.jpg"), "image/jpeg");
    CHECK_STR(mime_type_for_path("photo.JPEG"), "image/jpeg");
    CHECK_STR(mime_type_for_path("anim.gif"), "image/gif");
    CHECK_STR(mime_type_for_path("pic.webp"), "image/webp");
    CHECK_STR(mime_type_for_path("favicon.ico"), "image/x-icon");
    CHECK_STR(mime_type_for_path("font.woff"), "font/woff");
    CHECK_STR(mime_type_for_path("font.woff2"), "font/woff2");
    CHECK_STR(mime_type_for_path("app.wasm"), "application/wasm");
    CHECK_STR(mime_type_for_path("doc.pdf"), "application/pdf");
    CHECK_STR(mime_type_for_path("bundle.zip"), "application/zip");
    CHECK_STR(mime_type_for_path("clip.mp4"), "video/mp4");
    CHECK_STR(mime_type_for_path("song.mp3"), "audio/mpeg");
    CHECK_STR(mime_type_for_path("clip.ogg"), "audio/ogg");
    CHECK_STR(mime_type_for_path("blob.bin"), "application/octet-stream");
    CHECK_STR(mime_type_for_path("unknown.xyzzy"), "application/octet-stream");
    CHECK_STR(mime_type_for_path("Makefile"), "application/octet-stream");
    CHECK_STR(mime_type_for_path("dir.png/file"), "application/octet-stream");
    CHECK_STR(mime_type_for_path(".hidden"), "application/octet-stream");
    CHECK_STR(mime_type_for_path("trailing."), "application/octet-stream");
    CHECK_STR(mime_type_for_path("archive.tar.gz"), "application/gzip");
    CHECK_STR(mime_type_for_path(NULL), "application/octet-stream");
}

/* ------------------------------------------------------------------------- */

static void test_decode(void)
{
    char out[64];
    size_t len = 0;
    path_status st;
    const char *in;

#define DECODE_IS(lit, expect_ok, expect_out)                                 \
    do {                                                                      \
        in = (lit);                                                           \
        st = url_decode_path(in, strlen(in), out, sizeof(out), &len);         \
        CHECK_INT(st, (expect_ok));                                           \
        if ((expect_ok) == PATH_OK) {                                         \
            CHECK_STR(out, (expect_out));                                     \
            CHECK_INT(len, strlen(expect_out));                               \
        }                                                                     \
    } while (0)

    DECODE_IS("/hello%20world.txt", PATH_OK, "/hello world.txt");
    DECODE_IS("/%41%42%43", PATH_OK, "/ABC");
    DECODE_IS("/a%2e%2eb", PATH_OK, "/a..b");

    st = url_decode_path("/a%80", 5, out, sizeof(out), &len);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/a\x80");
    CHECK_INT(len, 3);
    CHECK_INT((unsigned char)out[2], 0x80);

    /* Invalid escapes and forbidden decoded bytes. */
    DECODE_IS("/%zz", PATH_BAD_REQUEST, "");
    DECODE_IS("/%2", PATH_BAD_REQUEST, "");
    DECODE_IS("/%", PATH_BAD_REQUEST, "");
    DECODE_IS("/a%00b", PATH_BAD_REQUEST, "");
    DECODE_IS("/a%0ab", PATH_BAD_REQUEST, "");
    DECODE_IS("/a%7fb", PATH_BAD_REQUEST, "");
    DECODE_IS("/a%2fb", PATH_BAD_REQUEST, "");
    DECODE_IS("/a%2Fb", PATH_BAD_REQUEST, "");
    DECODE_IS("/a%5cb", PATH_BAD_REQUEST, "");
    DECODE_IS("/a%5Cb", PATH_BAD_REQUEST, "");
    DECODE_IS("/a\\b", PATH_BAD_REQUEST, "");
    DECODE_IS("/a\x01", PATH_BAD_REQUEST, "");
    DECODE_IS("/a\x7f", PATH_BAD_REQUEST, "");

    /* Output capacity. */
    st = url_decode_path("/abcdef", 7, out, 4, &len);
    CHECK_INT(st, PATH_TOO_LONG);
    st = url_decode_path("/abc", 4, out, 5, &len);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/abc");
    CHECK_INT(len, 4);
    st = url_decode_path("/abc", 4, out, 4, &len);
    CHECK_INT(st, PATH_TOO_LONG);
#undef DECODE_IS
}

/* ------------------------------------------------------------------------- */

static void test_normalize(void)
{
    char out[128];
    size_t len = 0;
    int trailing = -1;

    path_status st;

    st = path_normalize("/", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/");
    CHECK_INT(len, 1);
    CHECK_INT(trailing, 1);

    st = path_normalize("/a/b", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/a/b");
    CHECK_INT(trailing, 0);

    st = path_normalize("/a/b/", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/a/b");
    CHECK_INT(trailing, 1);

    st = path_normalize("//a///b//", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/a/b");
    CHECK_INT(trailing, 1);

    st = path_normalize("/a/./b", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/a/b");
    CHECK_INT(trailing, 0);

    st = path_normalize("/a/../b", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/b");
    CHECK_INT(trailing, 0);

    st = path_normalize("/a/..", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/");
    CHECK_INT(trailing, 1);

    st = path_normalize("/.", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/");
    CHECK_INT(trailing, 1);

    st = path_normalize("/a/b/..", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/a");
    CHECK_INT(trailing, 1);

    st = path_normalize("/a/b/.", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/a/b");
    CHECK_INT(trailing, 1);

    st = path_normalize("/a//../b", out, sizeof(out), &len, &trailing);
    CHECK_INT(st, PATH_OK);
    CHECK_STR(out, "/b");
    CHECK_INT(trailing, 0);

    /* Escapes above the root. */
    CHECK_INT(path_normalize("/..", out, sizeof(out), &len, &trailing),
              PATH_FORBIDDEN);
    CHECK_INT(path_normalize("/../a", out, sizeof(out), &len, &trailing),
              PATH_FORBIDDEN);
    CHECK_INT(path_normalize("/a/../../b", out, sizeof(out), &len, &trailing),
              PATH_FORBIDDEN);
    CHECK_INT(path_normalize("/a/..//../", out, sizeof(out), &len, &trailing),
              PATH_FORBIDDEN);

    /* Missing leading slash. */
    CHECK_INT(path_normalize("a/b", out, sizeof(out), &len, &trailing),
              PATH_BAD_REQUEST);
    CHECK_INT(path_normalize("", out, sizeof(out), &len, &trailing),
              PATH_BAD_REQUEST);

    /* Capacity. */
    CHECK_INT(path_normalize("/abcdef", out, 4, &len, &trailing),
              PATH_TOO_LONG);
}

static void test_sanitize(void)
{
    char out[128];
    size_t len = 0;
    int trailing = 0;
    path_status st;
    const char *in;

#define SAN_IS(lit, want, want_out, want_trailing)                            \
    do {                                                                      \
        in = (lit);                                                           \
        trailing = -1;                                                        \
        len = 0;                                                              \
        st = path_sanitize(in, strlen(in), out, sizeof(out), &len,            \
                           &trailing);                                        \
        CHECK_INT(st, (want));                                                \
        if ((want) == PATH_OK) {                                              \
            CHECK_STR(out, (want_out));                                       \
            CHECK_INT(len, strlen(want_out));                                 \
            CHECK_INT(trailing, (want_trailing));                             \
        }                                                                     \
    } while (0)

    SAN_IS("/index.html?x=1&y=2", PATH_OK, "/index.html", 0);
    SAN_IS("/dir/?q", PATH_OK, "/dir", 1);
    SAN_IS("/hello%20world.txt", PATH_OK, "/hello world.txt", 0);
    SAN_IS("/%69ndex.html", PATH_OK, "/index.html", 0);
    SAN_IS("/a/../b", PATH_OK, "/b", 0);
    SAN_IS("/?../etc/passwd", PATH_OK, "/", 1);
    SAN_IS("///", PATH_OK, "/", 1);
    SAN_IS("/a/b/.", PATH_OK, "/a/b", 1);

    /* Traversal in every shape. */
    SAN_IS("/../etc/passwd", PATH_FORBIDDEN, "", 0);
    SAN_IS("/%2e%2e/etc/passwd", PATH_FORBIDDEN, "", 0);
    SAN_IS("/%2e%2e%2fetc/passwd", PATH_BAD_REQUEST, "", 0);
    SAN_IS("/..%2fetc/passwd", PATH_BAD_REQUEST, "", 0);
    SAN_IS("/..%5cetc", PATH_BAD_REQUEST, "", 0);
    SAN_IS("/a\\..\\b", PATH_BAD_REQUEST, "", 0);
    SAN_IS("/index.html%00.txt", PATH_BAD_REQUEST, "", 0);
    SAN_IS("/a%2fb", PATH_BAD_REQUEST, "", 0);
    SAN_IS("/%2e%2e", PATH_FORBIDDEN, "", 0);
    SAN_IS("/..", PATH_FORBIDDEN, "", 0);
    SAN_IS("/a/../../b", PATH_FORBIDDEN, "", 0);

    /* Malformed target forms. */
    SAN_IS("index.html", PATH_BAD_REQUEST, "", 0);
    SAN_IS("?x=1", PATH_BAD_REQUEST, "", 0);
    SAN_IS("/a#frag", PATH_BAD_REQUEST, "", 0);
    SAN_IS("", PATH_BAD_REQUEST, "", 0);
    SAN_IS("http://x/index.html", PATH_BAD_REQUEST, "", 0);
#undef SAN_IS

    /* Too long raw path (> 8192 bytes before '?'). */
    char big[PATH_MAX_RAW_TARGET + 16];
    big[0] = '/';
    memset(big + 1, 'a', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    CHECK_INT(path_sanitize(big, strlen(big), out, sizeof(out), &len,
                            &trailing), PATH_TOO_LONG);

    /* Very long path that fits the raw limit but not the output buffer. */
    char norm[16];
    memset(big + 1, 'a', PATH_MAX_RAW_TARGET - 1);
    big[PATH_MAX_RAW_TARGET] = '\0';
    CHECK_INT(path_sanitize(big, strlen(big), norm, sizeof(norm), &len,
                            &trailing), PATH_TOO_LONG);
}

/* ------------------------------------------------------------------------- */

static void check_range(const char *value, uint64_t total, range_result want,
                        uint64_t ws, uint64_t we)
{
    uint64_t s = 12345, e = 54321;
    range_result r = http_parse_range(value, strlen(value), total, &s, &e);
    CHECK_INT(r, want);
    if (want == RANGE_OK && r == RANGE_OK) {
        CHECK_INT(s, ws);
        CHECK_INT(e, we);
    }
}

static void test_range(void)
{
    check_range("bytes=0-9", 100, RANGE_OK, 0, 9);
    check_range("bytes=90-", 100, RANGE_OK, 90, 99);
    check_range("bytes=-10", 100, RANGE_OK, 90, 99);
    check_range("bytes=-200", 100, RANGE_OK, 0, 99);
    check_range("bytes=50-1000", 100, RANGE_OK, 50, 99);
    check_range("bytes=0-0", 100, RANGE_OK, 0, 0);
    check_range("bytes=99-99", 100, RANGE_OK, 99, 99);
    check_range("bytes=0-99", 100, RANGE_OK, 0, 99);
    check_range("bytes=0-", 100, RANGE_OK, 0, 99);
    check_range("BYTES=5-6", 100, RANGE_OK, 5, 6);
    check_range("bytes= 5-6 ", 100, RANGE_OK, 5, 6);
    check_range("bytes=-100", 100, RANGE_OK, 0, 99);

    check_range("bytes=100-", 100, RANGE_UNSATISFIABLE, 0, 0);
    check_range("bytes=100-200", 100, RANGE_UNSATISFIABLE, 0, 0);
    check_range("bytes=-0", 100, RANGE_UNSATISFIABLE, 0, 0);
    check_range("bytes=0-", 0, RANGE_UNSATISFIABLE, 0, 0);
    check_range("bytes=-5", 0, RANGE_UNSATISFIABLE, 0, 0);
    check_range("bytes=0-0", 0, RANGE_UNSATISFIABLE, 0, 0);

    check_range("bytes=10-5", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes=abc", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes=", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes=-", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes=1-2,3-4", 100, RANGE_IGNORE, 0, 0);
    check_range("items=0-5", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes=--5", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes=+1-2", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes=1 -2", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes=99999999999999999999999-", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes=0-99999999999999999999999", 100, RANGE_IGNORE, 0, 0);
    check_range("bytes=5", 100, RANGE_IGNORE, 0, 0);
}

/* ------------------------------------------------------------------------- */

static void test_dates(void)
{
    char buf[30];
    time_t t = 0;

    http_format_date(0, buf);
    CHECK_STR(buf, "Thu, 01 Jan 1970 00:00:00 GMT");
    CHECK_INT(strlen(buf), 29);

    http_format_date((time_t)784111777, buf);
    CHECK_STR(buf, "Sun, 06 Nov 1994 08:49:37 GMT");

    http_format_date((time_t)951782400, buf);
    CHECK_STR(buf, "Tue, 29 Feb 2000 00:00:00 GMT");

    CHECK_INT(http_parse_date("Sun, 06 Nov 1994 08:49:37 GMT", 29, &t), 0);
    CHECK_INT(t, 784111777);
    CHECK_INT(http_parse_date("Thu, 01 Jan 1970 00:00:00 GMT", 29, &t), 0);
    CHECK_INT(t, 0);
    CHECK_INT(http_parse_date("Tuesday, 29-Feb-00 00:00:00 GMT", 31, &t), 0);
    CHECK_INT(t, 951782400);
    CHECK_INT(http_parse_date("Sun Nov  6 08:49:37 1994", 24, &t), 0);
    CHECK_INT(t, 784111777);

    CHECK_INT(http_parse_date("Sunday, 06-Nov-94 08:49:37 GMT", 30, &t), 0);
    CHECK_INT(t, 784111777);

    CHECK_INT(http_parse_date("", 0, &t), -1);
    CHECK_INT(http_parse_date("not a date", 10, &t), -1);
    CHECK_INT(http_parse_date("Sun, 06 Nov 1994 08:49:37 UTC", 29, &t), -1);
    CHECK_INT(http_parse_date("Sun, 06 Foo 1994 08:49:37 GMT", 29, &t), -1);
    CHECK_INT(http_parse_date("Sun, 32 Nov 1994 08:49:37 GMT", 29, &t), -1);
    CHECK_INT(http_parse_date("Sun, 06 Nov 1994 24:49:37 GMT", 29, &t), -1);
    CHECK_INT(http_parse_date("Sun, 06 Nov 1994 08:49:37 GMT ", 30, &t), -1);
    CHECK_INT(http_parse_date("Sun Nov 31 08:49:37 1994", 24, &t), -1);
    CHECK_INT(http_parse_date("Sun, 0x Nov 1994 08:49:37 GMT", 29, &t), -1);
}

/* ------------------------------------------------------------------------- */

static void test_etag(void)
{
    CHECK_INT(http_etag_matches("\"abc\"", 5, "\"abc\""), 1);
    CHECK_INT(http_etag_matches("W/\"abc\"", 7, "\"abc\""), 1);
    CHECK_INT(http_etag_matches("w/\"abc\"", 7, "\"abc\""), 1);
    CHECK_INT(http_etag_matches("\"x\", \"abc\"", 11, "\"abc\""), 1);
    CHECK_INT(http_etag_matches("\"x\",W/\"abc\",\"y\"", 17, "\"abc\""), 1);
    CHECK_INT(http_etag_matches("*", 1, "\"abc\""), 1);
    CHECK_INT(http_etag_matches("\"x\"", 3, "\"abc\""), 0);
    CHECK_INT(http_etag_matches("\"abcd\"", 6, "\"abc\""), 0);
    CHECK_INT(http_etag_matches("", 0, "\"abc\""), 0);
    CHECK_INT(http_etag_matches("\"a,b\", \"abc\"", 13, "\"abc\""), 1);
    CHECK_INT(http_etag_matches("\"a,b\"", 5, "\"abc\""), 0);
    CHECK_INT(http_etag_matches("\"ABC\"", 5, "\"abc\""), 0);
}

/* ------------------------------------------------------------------------- */

static void expect_parse(const char *buf, size_t len, http_parse_result want,
                         int want_err, size_t want_consumed)
{
    http_request req;
    size_t consumed = 0;
    int err = 0;
    http_parse_result r = http_parse_request(buf, len, &req, &consumed, &err);
    CHECK_INT(r, want);
    if (want == HTTP_PARSE_ERROR) {
        CHECK_INT(err, want_err);
    }
    if (want == HTTP_PARSE_OK) {
        CHECK_INT(consumed, want_consumed);
    }
}

#define EXPECT(lit, want, err, consumed) \
    expect_parse((lit), strlen(lit), (want), (err), (consumed))

static size_t append_str(char *dst, const char *s)
{
    size_t n = strlen(s);
    memcpy(dst, s, n);
    return n;
}

static void test_parser(void)
{
    const char *req1 =
        "GET /index.html?x=1 HTTP/1.1\r\n"
        "hOsT: example.com\r\n"
        "User-Agent: unit-test\r\n"
        "Content-Length: 5\r\n"
        "X-Empty:\r\n"
        "\r\n"
        "HELLO";
    size_t req1_len = strlen(req1);
    http_request req;
    size_t consumed = 0;
    int err = 0;

    http_parse_result r = http_parse_request(req1, req1_len, &req, &consumed,
                                             &err);
    CHECK_INT(r, HTTP_PARSE_OK);
    CHECK_INT(consumed, req1_len - 5);
    CHECK_INT(req.method_len, 3);
    CHECK(memcmp(req.method, "GET", 3) == 0);
    CHECK_INT(req.target_len, strlen("/index.html?x=1"));
    CHECK(memcmp(req.target, "/index.html?x=1", strlen("/index.html?x=1")) == 0);
    CHECK_INT(req.minor, 1);
    CHECK_INT(req.header_count, 4);
    CHECK_INT(req.has_host, 1);
    CHECK_INT(req.has_content_length, 1);
    CHECK_INT(req.content_length, 5);
    const http_header *h = http_find_header(&req, "content-length");
    CHECK(h != NULL);
    if (h != NULL) {
        CHECK_INT(h->value_len, 1);
        CHECK(memcmp(h->value, "5", 1) == 0);
    }
    h = http_find_header(&req, "x-empty");
    CHECK(h != NULL && h->value_len == 0);
    CHECK(http_find_header(&req, "missing") == NULL);
    CHECK(http_request_wants_keepalive(&req));

    const http_header *ua = http_find_header(&req, "user-agent");
    CHECK(ua != NULL);
    CHECK(!http_header_contains_token(ua, "curl"));
    CHECK(http_header_contains_token(ua, "unit-test"));

    /* HTTP/1.0 defaults to close, keep-alive opt-in. */
    const char *r10 = "GET / HTTP/1.0\r\n\r\n";
    r = http_parse_request(r10, strlen(r10), &req, &consumed, &err);
    CHECK_INT(r, HTTP_PARSE_OK);
    CHECK_INT(req.minor, 0);
    CHECK(!http_request_wants_keepalive(&req));

    const char *r10k = "GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n";
    r = http_parse_request(r10k, strlen(r10k), &req, &consumed, &err);
    CHECK_INT(r, HTTP_PARSE_OK);
    CHECK(http_request_wants_keepalive(&req));

    const char *r10c =
        "GET / HTTP/1.0\r\nConnection: keep-alive, close\r\n\r\n";
    r = http_parse_request(r10c, strlen(r10c), &req, &consumed, &err);
    CHECK_INT(r, HTTP_PARSE_OK);
    CHECK(!http_request_wants_keepalive(&req));

    const char *r11c =
        "GET / HTTP/1.1\r\nHost: x\r\nConnection: foo, CLOSE\r\n\r\n";
    r = http_parse_request(r11c, strlen(r11c), &req, &consumed, &err);
    CHECK_INT(r, HTTP_PARSE_OK);
    CHECK(!http_request_wants_keepalive(&req));

    const char *r11ka =
        "GET / HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\n\r\n";
    r = http_parse_request(r11ka, strlen(r11ka), &req, &consumed, &err);
    CHECK_INT(r, HTTP_PARSE_OK);
    CHECK(http_request_wants_keepalive(&req));

    /* Pipelined data is left in the buffer. */
    const char *pipeline =
        "GET /a HTTP/1.1\r\nHost: x\r\n\r\nGET /b HTTP/1.1\r\nHost: x\r\n\r\n";
    r = http_parse_request(pipeline, strlen(pipeline), &req, &consumed, &err);
    CHECK_INT(r, HTTP_PARSE_OK);
    CHECK_INT(consumed, strlen(pipeline) - strlen("GET /b HTTP/1.1\r\nHost: x\r\n\r\n"));
    CHECK_INT(req.target_len, 2);
    CHECK(memcmp(req.target, "/a", 2) == 0);

    /* Incomplete inputs. */
    EXPECT("", HTTP_PARSE_NEED_MORE, 0, 0);
    EXPECT("GET / HTTP/1.1\r\n", HTTP_PARSE_NEED_MORE, 0, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\n", HTTP_PARSE_NEED_MORE, 0, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\n\r", HTTP_PARSE_NEED_MORE, 0, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\n\r\n", HTTP_PARSE_OK, 0,
           strlen("GET / HTTP/1.1\r\nHost: x\r\n\r\n"));

    /* Host validation. */
    EXPECT("GET / HTTP/1.1\r\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", HTTP_PARSE_ERROR,
           400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost:\r\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: a b\r\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nhost: [::1]:8080\r\n\r\n", HTTP_PARSE_OK, 0,
           strlen("GET / HTTP/1.1\r\nhost: [::1]:8080\r\n\r\n"));

    /* Request line malformedness. */
    EXPECT("GET  / HTTP/1.1\r\nHost: x\r\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1 x\r\nHost: x\r\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET /\r\nHost: x\r\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1\r\nHost: x\r\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / http/1.1\r\nHost: x\r\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT("G@T / HTTP/1.1\r\nHost: x\r\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT(" / HTTP/1.1\r\nHost: x\r\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    /* The parser accepts any non-space target; origin-form is enforced by the
     * request handler (which also accepts absolute-form for GET/HEAD). */
    EXPECT("GET foo HTTP/1.1\r\nHost: x\r\n\r\n", HTTP_PARSE_OK, 0,
           strlen("GET foo HTTP/1.1\r\nHost: x\r\n\r\n"));
    EXPECT("GET http://x/ HTTP/1.1\r\nHost: x\r\n\r\n", HTTP_PARSE_OK, 0,
           strlen("GET http://x/ HTTP/1.1\r\nHost: x\r\n\r\n"));
    EXPECT("OPTIONS * HTTP/1.1\r\nHost: x\r\n\r\n", HTTP_PARSE_OK, 0,
           strlen("OPTIONS * HTTP/1.1\r\nHost: x\r\n\r\n"));
    EXPECT("CONNECT example.com:443 HTTP/1.1\r\nHost: x\r\n\r\n",
           HTTP_PARSE_OK, 0,
           strlen("CONNECT example.com:443 HTTP/1.1\r\nHost: x\r\n\r\n"));
    EXPECT("GET / HTTP/2.0\r\nHost: x\r\n\r\n", HTTP_PARSE_ERROR, 505, 0);
    EXPECT("GET / HTTP/1.2\r\nHost: x\r\n\r\n", HTTP_PARSE_ERROR, 505, 0);
    EXPECT("GET / HTTP/0.9\r\nHost: x\r\n\r\n", HTTP_PARSE_ERROR, 505, 0);
    EXPECT("get / HTTP/1.1\r\nHost: x\r\n\r\n", HTTP_PARSE_OK, 0,
           strlen("get / HTTP/1.1\r\nHost: x\r\n\r\n"));

    /* Line endings. */
    EXPECT("GET / HTTP/1.1\nHost: x\n\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\n\r\n", HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\rX: y\r\n\r\n", HTTP_PARSE_ERROR, 400,
           0);

    /* NUL bytes. */
    const char nul_req[] = "GET / HTTP/1.1\r\nHost: x\0y\r\n\r\n";
    expect_parse(nul_req, sizeof(nul_req) - 1, HTTP_PARSE_ERROR, 400, 0);

    /* Header field syntax. */
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\nBad Header: y\r\n\r\n",
           HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\nBad : y\r\n\r\n", HTTP_PARSE_ERROR,
           400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\nNoColon\r\n\r\n", HTTP_PARSE_ERROR,
           400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\n: empty\r\n\r\n", HTTP_PARSE_ERROR,
           400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\n Fold: y\r\n\r\n", HTTP_PARSE_ERROR,
           400, 0);
    const char ctl_val[] = "GET / HTTP/1.1\r\nHost: x\r\nX: a\x01b\r\n\r\n";
    expect_parse(ctl_val, sizeof(ctl_val) - 1, HTTP_PARSE_ERROR, 400, 0);
    const char tab_val[] = "GET / HTTP/1.1\r\nHost: x\r\nX: a\tb\r\n\r\n";
    size_t tab_len = sizeof(tab_val) - 1;
    expect_parse(tab_val, tab_len, HTTP_PARSE_OK, 0, tab_len);

    /* Content-Length and Transfer-Encoding validation. */
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\nContent-Length: abc\r\n\r\n",
           HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\nContent-Length: -1\r\n\r\n",
           HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\nContent-Length:\r\n\r\n",
           HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\n"
           "Content-Length: 1\r\n\r\n",
           HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\nContent-Length: "
           "999999999999999999999999999\r\n\r\n",
           HTTP_PARSE_ERROR, 400, 0);
    EXPECT("GET / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
           "Content-Length: 5\r\n\r\n",
           HTTP_PARSE_ERROR, 400, 0);
    const char *te_only =
        "GET / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
    r = http_parse_request(te_only, strlen(te_only), &req, &consumed, &err);
    CHECK_INT(r, HTTP_PARSE_OK);
    CHECK_INT(req.has_transfer_encoding, 1);
    CHECK_INT(consumed, strlen(te_only));

    /* Oversized request line -> 414. */
    char big[20000];
    size_t pos = 0;
    pos += append_str(big + pos, "GET /");
    memset(big + pos, 'a', 9000);
    pos += 9000;
    pos += append_str(big + pos, " HTTP/1.1\r\nHost: x\r\n\r\n");
    expect_parse(big, pos, HTTP_PARSE_ERROR, 414, 0);

    /* Oversized header block -> 431. */
    pos = 0;
    pos += append_str(big + pos, "GET / HTTP/1.1\r\nHost: x\r\n");
    while (pos < 17000) {
        pos += append_str(big + pos,
                          "X-Pad: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n");
    }
    expect_parse(big, pos, HTTP_PARSE_ERROR, 431, 0);

    /* Exactly at the 16 KiB header limit is accepted; one byte more -> 431. */
    pos = 0;
    pos += append_str(big + pos, "GET / HTTP/1.1\r\nHost: x\r\nX-Big: ");
    size_t fill = HTTP_MAX_HEADER_BYTES - pos - 4;
    memset(big + pos, 'a', fill);
    pos += fill;
    pos += append_str(big + pos, "\r\n\r\n");
    CHECK_INT(pos, HTTP_MAX_HEADER_BYTES);
    expect_parse(big, pos, HTTP_PARSE_OK, 0, pos);

    pos = 0;
    pos += append_str(big + pos, "GET / HTTP/1.1\r\nHost: x\r\nX-Big: ");
    fill = HTTP_MAX_HEADER_BYTES - pos - 4 + 1;
    memset(big + pos, 'a', fill);
    pos += fill;
    pos += append_str(big + pos, "\r\n\r\n");
    expect_parse(big, pos, HTTP_PARSE_ERROR, 431, 0);

    /* Header count limit: 100 headers OK, 101 -> 431. */
    pos = 0;
    pos += append_str(big + pos, "GET / HTTP/1.1\r\nHost: x\r\n");
    for (int i = 0; i < 99; i++) {
        pos += (size_t)snprintf(big + pos, sizeof(big) - pos, "X-H-%d: v\r\n", i);
    }
    pos += append_str(big + pos, "\r\n");
    expect_parse(big, pos, HTTP_PARSE_OK, 0, pos);

    pos = 0;
    pos += append_str(big + pos, "GET / HTTP/1.1\r\nHost: x\r\n");
    for (int i = 0; i < 100; i++) {
        pos += (size_t)snprintf(big + pos, sizeof(big) - pos, "X-H-%d: v\r\n", i);
    }
    pos += append_str(big + pos, "\r\n");
    expect_parse(big, pos, HTTP_PARSE_ERROR, 431, 0);
}

/* ------------------------------------------------------------------------- */

static void test_status_and_helpers(void)
{
    CHECK_STR(http_status_text(200), "OK");
    CHECK_STR(http_status_text(206), "Partial Content");
    CHECK_STR(http_status_text(301), "Moved Permanently");
    CHECK_STR(http_status_text(304), "Not Modified");
    CHECK_STR(http_status_text(400), "Bad Request");
    CHECK_STR(http_status_text(403), "Forbidden");
    CHECK_STR(http_status_text(404), "Not Found");
    CHECK_STR(http_status_text(405), "Method Not Allowed");
    CHECK_STR(http_status_text(408), "Request Timeout");
    CHECK_STR(http_status_text(413), "Content Too Large");
    CHECK_STR(http_status_text(414), "URI Too Long");
    CHECK_STR(http_status_text(416), "Range Not Satisfiable");
    CHECK_STR(http_status_text(431), "Request Header Fields Too Large");
    CHECK_STR(http_status_text(500), "Internal Server Error");
    CHECK_STR(http_status_text(501), "Not Implemented");
    CHECK_STR(http_status_text(503), "Service Unavailable");
    CHECK_STR(http_status_text(505), "HTTP Version Not Supported");
    CHECK_STR(http_status_text(299), "Unknown");

    http_header h;
    h.name = "Connection";
    h.name_len = 10;
    h.value = " foo, Keep-Alive , bar";
    h.value_len = strlen(h.value);
    CHECK(http_header_contains_token(&h, "keep-alive"));
    CHECK(http_header_contains_token(&h, "foo"));
    CHECK(http_header_contains_token(&h, "bar"));
    CHECK(!http_header_contains_token(&h, "baz"));
    CHECK(!http_header_contains_token(NULL, "foo"));
}

int main(void)
{
    test_mime();
    test_decode();
    test_normalize();
    test_sanitize();
    test_range();
    test_dates();
    test_etag();
    test_parser();
    test_status_and_helpers();

    if (g_failures == 0) {
        printf("unit tests: %d checks passed\n", g_checks);
        return 0;
    }
    fprintf(stderr, "unit tests: %d of %d checks FAILED\n", g_failures,
            g_checks);
    return 1;
}
