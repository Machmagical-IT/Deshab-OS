#ifndef JSMINI_H
#define JSMINI_H

/* Small, dependency-free JavaScript subset for the ring-3 browser.
   It is deliberately integer-only and has no heap: tokens, strings and
   variables live in fixed pools so it can run inside a flat .app. */
typedef void (*js_output_fn)(const char *s, int n);
typedef void (*js_alert_fn)(const char *s, int n);

void js_run(const char *src, int len, js_output_fn out, js_alert_fn alert);
void js_set_document(const char *html);

#endif
