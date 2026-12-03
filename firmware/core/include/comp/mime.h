/* Internet mail format (RFC 5322 / MIME) for the mail app: reading headers, getting the readable
 * text out of a message (multipart, quoted-printable, base64, UTF-8 and Latin-1 to the screen's
 * CP437, HTML to text), dates, and building outgoing messages. */
#ifndef COMP_MIME_H
#define COMP_MIME_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

/* the unfolded value of the first header called name (case-insensitive); false if absent */
bool mime_header(const char *msg, size_t len, const char *name, char *out, size_t n);
/* RFC 2047 encoded words decoded, the result in CP437 */
void mime_decode_words(const char *in, char *out, size_t n);
/* the readable body: the first text/plain part (or text/html as text), decoded to CP437. Names of
 * attachments go to attach (", "-separated). Returns the text length. */
size_t mime_text(const char *msg, size_t len, char *out, size_t cap, char *attach, size_t acap);
/* "Thu, 3 Dec 2026 14:05:00 +0100" -> unix time (UTC); 0 if unreadable */
time_t mime_parse_date(const char *s);
void mime_format_date(time_t utc, int offset_min, char *out, size_t n);
/* a header value in CP437 -> ASCII, or an RFC 2047 UTF-8 word when needed */
void mime_encode_word(const char *cp437, char *out, size_t n);
/* the addresses in a To/Cc field ("Ada <ada@x.org>, bob@y.com"): count found */
int mime_addresses(const char *field, char out[][128], int max);
/* the display name, or the address, of a From field: "Ada Lovelace" */
void mime_from_name(const char *field, char *out, size_t n);

#endif
