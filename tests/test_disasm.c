/*
 * test_disasm.c - the text of an instruction word depends on the word alone.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 */
#include <stdio.h>
#include <string.h>

#include "cpu_types.h"
#include "cpu_protos.h"

int main(void)
{
    static const CpuType types[] = {ND100, ND110CX};
    int failed = 0;
    for (int t = 0; t < 2; t++)
    {
        g_current_cpu_type = types[t];
        for (int w = 0; w <= 0xFFFF; w++)
        {
            char a[64], b[64], other[64];
            disasm_op_to_str(other, sizeof other, 0044000); /* LDA: what it leaves on the stack */
            disasm_op_to_str(a, sizeof a, (uint16_t)w);
            disasm_op_to_str(other, sizeof other, 0124000); /* JMP */
            disasm_op_to_str(b, sizeof b, (uint16_t)w);
            if (strcmp(a, b) != 0)
            {
                printf("FAIL: CPU type %d, %06o: '%s' and '%s'\n", (int)types[t], (unsigned)w, a, b);
                failed++;
            }
        }
        char text[64];
        disasm_op_to_str(text, sizeof text, 0140133);
        if (strcmp(text, t == 0 ? "UNDEF" : "VERSN") != 0)
        {
            printf("FAIL: 140133 is '%s'\n", text);
            failed++;
        }
        /* Register codes are bits 0-3 (ND-06.014.2A section 3.3.4, page 176): 150102B is
         * TRR LMP, 150122B (bit 4 set) is no instruction, as in the CPU's table. */
        disasm_op_to_str(text, sizeof text, 0150102);
        if (strcmp(text, "TRR LMP") != 0)
        {
            printf("FAIL: 150102 is '%s'\n", text);
            failed++;
        }
        disasm_op_to_str(text, sizeof text, 0150122);
        if (strcmp(text, "UNDEF") != 0)
        {
            printf("FAIL: 150122 is '%s'\n", text);
            failed++;
        }
    }
    printf("disasm: %d failed\n", failed);
    return failed ? 1 : 0;
}
