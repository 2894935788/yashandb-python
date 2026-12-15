#ifndef ANCHOR_ANP_NUMBER_AS_H
#define ANCHOR_ANP_NUMBER_AS_H

#include "Python.h"
#include "anp_cli.h"

int anpParseNumberAs(PyObject *obj, AnpNumberAs *out);
const char *anpNumberAsToString(AnpNumberAs mode);
PyObject *anpConvertNumberText(AnpNumberAs mode, const char *text);

/* Purpose: short text form for bind-parameter readback (`select :1 from dual`).
 * Not part of number_as='str' -- real NUMBER columns pass through unchanged. */
PyObject *anpNormalizeNumberText(const char *text);

#endif //ANCHOR_ANP_NUMBER_AS_H
