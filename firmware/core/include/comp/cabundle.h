/* Trusted root certificates (generated: tools/gen_cabundle.py). */
#ifndef COMP_CABUNDLE_H
#define COMP_CABUNDLE_H

typedef struct {
    const unsigned char *der;
    unsigned short len;
    unsigned short subject_off, subject_len;   /* the raw subject Name inside der */
} ca_entry_t;

extern const ca_entry_t ca_bundle[];
extern const int ca_bundle_count;

#endif
