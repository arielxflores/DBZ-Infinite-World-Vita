/* The 128-bit multimedia instructions that the recompiler does not write out inline (mmi_impl.h has them). */
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "mmi_impl.h"
#undef mmi_op

void mmi_unimpl(int op) {
    char key[24];
    snprintf(key, sizeof key, "mmi%d", op);
    rt_log_once(key, "MMI operation %d not implemented", op);
}

void mmi_op(CPU *c, int op, int sa, Q *d, const Q *s, const Q *t) { mmi_op_inline(c, op, sa, d, s, t); }
