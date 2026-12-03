/* mime.c: headers, encoded words, multipart bodies, transfer encodings, charsets, dates, addresses. */
#include "comp/mime.h"
#include "comp/util.h"
#include "test.h"

TEST(mime_headers_and_words)
{
    const char *m = "From: =?UTF-8?Q?Ren=C3=A9e?= <renee@example.org>\r\n"
                    "Subject: =?utf-8?B?Q2Fmw6k=?= =?utf-8?B?IHRvZGF5?=\r\n"
                    "To: a@x.org,\r\n  \"Bob, Jr\" <bob@y.org>\r\n"
                    "Date: Thu, 3 Dec 2026 14:05:00 +0100\r\n\r\nbody\r\n";
    char v[256];
    CHECK(mime_header(m, strlen(m), "subject", v, sizeof v));
    char d[256];
    mime_decode_words(v, d, sizeof d);
    CHECK_EQ_STR(d, "Caf\x82 today");
    CHECK(mime_header(m, strlen(m), "To", v, sizeof v));
    CHECK_EQ_STR(v, "a@x.org, \"Bob, Jr\" <bob@y.org>");
    char addrs[4][128];
    CHECK(mime_addresses(v, addrs, 4) == 2 && !strcmp(addrs[0], "a@x.org") && !strcmp(addrs[1], "bob@y.org"));
    CHECK(mime_header(m, strlen(m), "From", v, sizeof v));
    mime_from_name(v, d, sizeof d);
    CHECK_EQ_STR(d, "Ren\x82" "e");
    mime_from_name("<x@y.z>", d, sizeof d);
    CHECK_EQ_STR(d, "x@y.z");
    CHECK(!mime_header(m, strlen(m), "Cc", v, sizeof v) && !v[0]);
    CHECK(!mime_header(m, strlen(m), "body", v, sizeof v));
    /* dates */
    CHECK(mime_header(m, strlen(m), "Date", v, sizeof v));
    CHECK(mime_parse_date(v) == 1796303100);
    CHECK(mime_parse_date("3 Dec 2026 13:05 GMT") == 1796303100);
    CHECK(mime_parse_date("garbage") == 0);
    mime_format_date(1796303100, 60, d, sizeof d);
    CHECK_EQ_STR(d, "Thu, 3 Dec 2026 14:05:00 +0100");
    mime_format_date(0, -330, d, sizeof d);
    CHECK_EQ_STR(d, "Wed, 31 Dec 1969 18:30:00 -0530");
    mime_encode_word("plain", d, sizeof d);
    CHECK_EQ_STR(d, "plain");
    mime_encode_word("caf\x82", d, sizeof d);
    CHECK_EQ_STR(d, "=?UTF-8?B?Y2Fmw6k=?=");
}

TEST(mime_bodies)
{
    char out[1024], att[256];
    const char *simple = "Subject: x\n\nHello\nworld\n";
    CHECK(mime_text(simple, strlen(simple), out, sizeof out, att, sizeof att) == 12);
    CHECK_EQ_STR(out, "Hello\nworld\n");
    const char *qp = "Content-Type: text/plain; charset=iso-8859-1\r\nContent-Transfer-Encoding: quoted-printable\r\n\r\n"
                     "Caf=E9 au lait, a long line that is =\r\nsoft-broken.\r\n";
    mime_text(qp, strlen(qp), out, sizeof out, att, sizeof att);
    CHECK_EQ_STR(out, "Caf\x82 au lait, a long line that is soft-broken.\n");
    const char *multi =
        "MIME-Version: 1.0\r\nContent-Type: multipart/mixed; boundary=\"OUTER\"\r\n\r\n"
        "preamble\r\n--OUTER\r\nContent-Type: multipart/alternative; boundary=INNER\r\n\r\n"
        "--INNER\r\nContent-Type: text/html; charset=utf-8\r\n\r\n<p>Html <b>version</b></p>\r\n"
        "--INNER\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Transfer-Encoding: base64\r\n\r\n"
        "UGxhaW4gdmVyc2lvbiDigJQgw7xi\r\nZXIK\r\n--INNER--\r\n"
        "--OUTER\r\nContent-Type: application/pdf; name=\"report.pdf\"\r\nContent-Disposition: attachment; filename=\"report.pdf\"\r\n"
        "Content-Transfer-Encoding: base64\r\n\r\nJVBERi0=\r\n"
        "--OUTER\r\nContent-Type: image/png\r\nContent-Disposition: attachment; filename*=x; filename=\"=?utf-8?Q?f=C3=B6to.png?=\"\r\n\r\nxx\r\n"
        "--OUTER--\r\nepilogue\r\n";
    mime_text(multi, strlen(multi), out, sizeof out, att, sizeof att);
    CHECK_EQ_STR(out, "Plain version - \x81" "ber\n");    /* the plain part wins over HTML */
    CHECK_EQ_STR(att, "report.pdf, f\x94to.png");
    const char *html_only = "Content-Type: text/html\r\n\r\n<html><body><h1>Hi</h1><p>A &amp; B</p></body></html>";
    mime_text(html_only, strlen(html_only), out, sizeof out, NULL, 0);
    CHECK_EQ_STR(out, "# Hi\n\nA & B\n\n");
    /* a body bigger than the buffer is cut, not overrun */
    char small[16];
    CHECK(mime_text(simple, strlen(simple), small, sizeof small, NULL, 0) <= 15);
}
