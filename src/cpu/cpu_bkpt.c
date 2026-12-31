/*
 * cpu_bkpt.c - Breakpoint manager: add, remove, clear and step breakpoints by address.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2025 Ronny Hansen
 *
 * This file is originated from the nd100x project.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program (in the main directory of the nd100em
 * distribution in the file COPYING); if not, see <http://www.gnu.org/licenses/>.
 */

#include <stdlib.h>
#include <string.h>

#include "cpu_types.h"
#include "cpu_protos.h"
#include "../ndlib/log.h"
#include "expr_eval.h"
#include "cpu_calls.h"
static CpuStopReason stop_reason_from_breakpoint(BreakpointType);


BreakpointManager *g_breakpoint_mgr;

// PC-breakpoint hot-path gates (mirror the watchpoint design).
int g_breakpoint_entry_count = 0;  // live breakpoint entries (any type)
int g_breakpoint_step_pending = 0; // nonzero while a single-step is in flight
uint8_t g_breakpoint_bitmap[8192]; // 1 bit per 16-bit PC address

/// @brief Rebuild the PC-breakpoint bitmap from the live entries
static void breakpoint_bitmap_rebuild(void)
{
    memset(g_breakpoint_bitmap, 0, sizeof(g_breakpoint_bitmap));
    g_breakpoint_entry_count = 0;
    if (!g_breakpoint_mgr)
    {
        return;
    }
    for (int h = 0; h < HASH_SIZE; h++)
    {
        for (BreakpointEntry *curr = g_breakpoint_mgr->buckets[h]; curr; curr = curr->next)
        {
            g_breakpoint_bitmap[curr->address >> 3] |= (1 << (curr->address & 7));
            g_breakpoint_entry_count++;
        }
    }
}

/// @brief Hash function for the breakpoint manager
/// @param address Memory address to hash
/// @return Hash value
static int hash_address(uint16_t address)
{
    return address % HASH_SIZE;
}

/// @brief Initialize the breakpoint manager
/// @return void
/// @note Initialize the breakpoint manager
void bkpt_manager_init(void)
{
    /* Static storage: one manager for the process lifetime, so nothing can
     * fail here and cleanup has nothing to free. */
    static BreakpointManager s_mgr;
    g_breakpoint_mgr = &s_mgr;

    g_breakpoint_mgr->step_count = 0;
    g_breakpoint_mgr->step_pil = -1;
    g_breakpoint_mgr->step_pcr = -1;
    g_breakpoint_mgr->program_pil = -1;
    g_breakpoint_mgr->program_pcr = -1;
    g_breakpoint_mgr->program_from_first_stop = false;
    memset(g_breakpoint_mgr->buckets, 0, sizeof(g_breakpoint_mgr->buckets));
}

/// @brief The PCR of the running level without the ring bits
/// @return The page-table fields and level field of the PCR: which page tables the running
///         program uses (see BKPT_PCR_MASK for why the ring is left out)
int32_t bkpt_current_pcr(void)
{
    return (int32_t)(g_reg->reg_PCR[CURR_LEVEL] & BKPT_PCR_MASK);
}

/// @brief Does the running program match a level and PCR (-1: any)?
static bool context_matches(int8_t pil, int32_t pcr)
{
    if (pil >= 0 && pil != (int8_t)CURR_LEVEL)
    {
        return false;
    }
    if (pcr >= 0 && pcr != bkpt_current_pcr())
    {
        return false;
    }
    return true;
}

/// @brief Name the program of the debug session (see cpu_types.h)
void bkpt_program_set(int8_t pil, int32_t pcr, bool from_first_stop)
{
    if (g_breakpoint_mgr == NULL)
    {
        bkpt_manager_init();
    }
    g_breakpoint_mgr->program_pil = pil;
    g_breakpoint_mgr->program_pcr = (pcr >= 0) ? (int32_t)((uint32_t)pcr & BKPT_PCR_MASK) : -1;
    g_breakpoint_mgr->program_from_first_stop = from_first_stop;
}

/// @brief The program of the debug session
/// @return false when no program is named (and none taken from a first stop yet)
bool bkpt_program_get(int8_t *pil, int32_t *pcr)
{
    if (g_breakpoint_mgr == NULL || g_breakpoint_mgr->program_pil < 0)
    {
        return false;
    }
    *pil = g_breakpoint_mgr->program_pil;
    *pcr = g_breakpoint_mgr->program_pcr;
    return true;
}

/// @brief Does a breakpoint entry belong to the program that runs now?
/// A temporary breakpoint (a step) carries its own level and PCR. A user breakpoint without
/// its own level belongs to the program of the session, when one is named.
static bool entry_context_matches(const BreakpointEntry *bp)
{
    if (bp->pil >= 0 || bp->pcr >= 0 || bp->type == BP_TYPE_TEMPORARY)
    {
        return context_matches(bp->pil, bp->pcr);
    }
    return context_matches(g_breakpoint_mgr->program_pil, g_breakpoint_mgr->program_pcr);
}

/// Does memory hold the breakpoint's code words at its address? Read through the page table
/// the running level fetches with (trap-free). No words: yes.
static bool entry_code_matches(const BreakpointEntry *bp)
{
    for (int k = 0; k < bp->code_count; k++)
    {
        int w = Dbg_ReadVirtualMemoryISpace((uint16_t)(bp->address + k));
        if (w != (int)bp->code[k])
        {
            return false;
        }
    }
    return true;
}

/// @brief Give the user breakpoints at an address the program's code words there
/// @param address Breakpoint address
/// @param words The words from that address on (the CODE line of the source map)
/// @param count Number of words; more than BKPT_CODE_WORDS are not compared
void bkpt_manager_expect_code(uint16_t address, const uint16_t *words, int count)
{
    if (g_breakpoint_mgr == NULL)
    {
        return;
    }
    if (count > BKPT_CODE_WORDS)
    {
        count = BKPT_CODE_WORDS;
    }
    for (BreakpointEntry *e = g_breakpoint_mgr->buckets[hash_address(address)]; e; e = e->next)
    {
        if (e->address == address && e->type != BP_TYPE_TEMPORARY)
        {
            for (int k = 0; k < count; k++)
            {
                e->code[k] = words[k];
            }
            e->code_count = count;
        }
    }
}

/// @brief Cleanup the breakpoint manager
/// @return void
/// @note Clean up and free the breakpoint manager memory
void bkpt_manager_cleanup(void)
{
    if (g_breakpoint_mgr)
    {
        bkpt_manager_clear();
        g_breakpoint_mgr = NULL; /* the lazy "if (mgr == NULL) init" callers re-create it */
    }
}

/// @brief Set the step count to 1
/// @return void
/// @note Used by the debugger to single step
void bkpt_manager_step_one(void)
{
    bkpt_manager_step_one_ctx(-1, -1);
}

/// @brief Single step that belongs to one program
/// @param pil Level of the program, -1 any
/// @param pcr PCR of the program (ring bits ignored), -1 any
/// @note The step ends before the next instruction of that program, after at least one
///       instruction has run: instructions run meanwhile on other levels or with other page
///       tables (SINTRAN, another program on the same level) do not end it.
void bkpt_manager_step_one_ctx(int8_t pil, int32_t pcr)
{
    if (g_breakpoint_mgr == NULL)
    {
        bkpt_manager_init();
    }
    g_breakpoint_mgr->step_count = 1;
    g_breakpoint_mgr->step_pil = pil;
    g_breakpoint_mgr->step_pcr = (pcr >= 0) ? (int32_t)((uint32_t)pcr & BKPT_PCR_MASK) : -1;
    g_breakpoint_step_pending = 1;
}

/// @brief The step that was running is over: a breakpoint, a watchpoint or a pause stopped the
///        run. Its temporary breakpoints and its pending single step go with it.
void bkpt_step_end(void)
{
    if (g_breakpoint_mgr == NULL)
    {
        return;
    }
    g_breakpoint_mgr->step_count = 0;
    g_breakpoint_step_pending = 0;
    bkpt_manager_clear_type(BP_TYPE_TEMPORARY);
}

/* the logpoint hook (bkpt_set_log_hook, cpu_types.h) */
static BkptLogHook s_log_hook = NULL;

/// @brief Set the logpoint hook (NULL: none)
void bkpt_set_log_hook(BkptLogHook hook)
{
    s_log_hook = hook;
}

/// @brief Add breakpoint (create new entry or append to list)
/// @param address Memory address to add breakpoint to
/// @param type Breakpoint type (user, function, data, instruction, temporary)
/// @param condition Condition expression (optional - not yet supported)
/// @param hitCondition Hit condition expression (optional)
/// @param logMessage Log message (optional)
void bkpt_manager_add(uint16_t address, BreakpointType type, const char *condition,
                      const char *hit_condition, const char *log_message)
{
    bkpt_manager_add_ctx(address, type, condition, hit_condition, log_message, -1, -1);
}

/// @brief Add breakpoint that fires only on one level with one PCR (see cpu_types.h)
void bkpt_manager_add_ctx(uint16_t address, BreakpointType type, const char *condition,
                          const char *hit_condition, const char *log_message, int8_t pil,
                          int32_t pcr)
{

    if (g_breakpoint_mgr == NULL)
    {
        bkpt_manager_init();
    }

    int h = hash_address(address);

    // Prevent adding duplicate temporary breakpoint at address
    if (type == BP_TYPE_TEMPORARY)
    {
        BreakpointEntry *curr = g_breakpoint_mgr->buckets[h];
        while (curr)
        {
            if (curr->address == address && curr->type == BP_TYPE_TEMPORARY)
            {
                LOG(LOG_CAT_DAP, LOG_DEBUG, "Temporary breakpoint already exists at %04X", address);
                return; // skip adding
            }
            curr = curr->next;
        }
    }

    BreakpointEntry *entry = (BreakpointEntry *)malloc(sizeof(BreakpointEntry));
    entry->address = address;
    entry->type = type;
    entry->condition = condition ? strdup(condition) : NULL;
    entry->hitCondition = hit_condition ? strdup(hit_condition) : NULL;
    entry->logMessage = log_message ? strdup(log_message) : NULL;
    entry->source = NULL;
    entry->hitCount = 0;
    entry->pil = pil;
    entry->pcr = (pcr >= 0) ? (int32_t)((uint32_t)pcr & BKPT_PCR_MASK) : -1;
    entry->code_count = 0;
    entry->after_call = 0;
    if (!bkpt_hit_condition_read(hit_condition, &entry->hit))
    {
        LOG(LOG_CAT_DAP, LOG_WARN, "Breakpoint at %06o: hit condition not understood: %s", address,
            hit_condition);
        entry->hit.op = HIT_ALWAYS;
        entry->hit.count = 0;
    }
    entry->next = g_breakpoint_mgr->buckets[h];

    g_breakpoint_mgr->buckets[h] = entry;

    g_breakpoint_bitmap[address >> 3] |= (1 << (address & 7));
    g_breakpoint_entry_count++;
}

void bkpt_manager_add_return(uint16_t address, int8_t pil, int32_t pcr, uint64_t after_call)
{
    bkpt_manager_add_ctx(address, BP_TYPE_TEMPORARY, NULL, NULL, NULL, pil, pcr);
    for (BreakpointEntry *e = g_breakpoint_mgr->buckets[hash_address(address)]; e; e = e->next)
    {
        if (e->address == address && e->type == BP_TYPE_TEMPORARY)
        {
            e->after_call = after_call;
        }
    }
}

bool bkpt_hit_condition_read(const char *text, BkptHitRule *rule)
{
    static const struct
    {
        const char *text;
        BkptHitOp op;
    } ops[] = {{"==", HIT_EQUAL}, {">=", HIT_AT_LEAST}, {"<=", HIT_AT_MOST}, {"=", HIT_EQUAL},
               {">", HIT_MORE},   {"<", HIT_LESS},      {"%", HIT_EVERY}};
    BkptHitRule r = {HIT_EQUAL, 0};
    const char *p = text ? text : "";

    p += strspn(p, " \t");
    if (*p == '\0')
    {
        rule->op = HIT_ALWAYS;
        rule->count = 0;
        return true;
    }
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++)
    {
        const size_t n = strlen(ops[i].text);
        if (strncmp(p, ops[i].text, n) == 0)
        {
            r.op = ops[i].op;
            p += n;
            break;
        }
    }
    p += strspn(p, " \t");
    if (*p < '0' || *p > '9')
    {
        return false;
    }
    char *end = NULL;
    const unsigned long long n = strtoull(p, &end, 10);
    end += strspn(end, " \t");
    if (*end != '\0' || n == 0 || n > UINT32_MAX)
    {
        return false;
    }
    r.count = (uint32_t)n;
    *rule = r;
    return true;
}

/// @brief Count one more time a breakpoint is reached
/// @return true when its hit condition stops the program this time
static bool count_hit(BreakpointEntry *bp)
{
    if (bp->hitCount != UINT32_MAX)
    {
        bp->hitCount++;
    }
    switch (bp->hit.op)
    {
    case HIT_EQUAL:
        return bp->hitCount == bp->hit.count;
    case HIT_AT_LEAST:
        return bp->hitCount >= bp->hit.count;
    case HIT_MORE:
        return bp->hitCount > bp->hit.count;
    case HIT_LESS:
        return bp->hitCount < bp->hit.count;
    case HIT_AT_MOST:
        return bp->hitCount <= bp->hit.count;
    case HIT_EVERY:
        return bp->hitCount % bp->hit.count == 0;
    case HIT_ALWAYS:
    default:
        return true;
    }
}

/// @brief Remove entries at address matching type (or all if type == -1)
/// @param address Memory address to remove breakpoints from
/// @param type Breakpoint type to remove (or all if type == -1)
void bkpt_manager_remove(uint16_t address, int type)
{
    int h = hash_address(address);
    BreakpointEntry *prev = NULL;
    BreakpointEntry *curr = g_breakpoint_mgr->buckets[h];

    while (curr)
    {
        if (curr->address == address && (type == -1 || (int)curr->type == type))
        {
            BreakpointEntry *to_delete = curr;
            if (prev)
            {
                prev->next = curr->next;
            }
            else
            {
                g_breakpoint_mgr->buckets[h] = curr->next;
            }

            free(to_delete->condition);
            free(to_delete->hitCondition);
            free(to_delete->logMessage);
            free(to_delete->source);
            free(to_delete);
            curr = (prev) ? prev->next : g_breakpoint_mgr->buckets[h];
        }
        else
        {
            prev = curr;
            curr = curr->next;
        }
    }
    breakpoint_bitmap_rebuild();
}

/// @brief Clear all breakpoints
/// @return void
/// @note Clear all breakpoints
void bkpt_manager_clear(void)
{
    if (!g_breakpoint_mgr)
    {
        return; // none were ever set
    }
    for (int h = 0; h < HASH_SIZE; h++)
    {
        BreakpointEntry *curr = g_breakpoint_mgr->buckets[h];
        while (curr)
        {
            BreakpointEntry *next = curr->next;
            free(curr->condition);
            free(curr->hitCondition);
            free(curr->logMessage);
            free(curr->source);
            free(curr);
            curr = next;
        }
        g_breakpoint_mgr->buckets[h] = NULL;
    }
    memset(g_breakpoint_bitmap, 0, sizeof(g_breakpoint_bitmap));
    g_breakpoint_entry_count = 0;
}

/// @brief Remove the breakpoints of one type; with source not NULL only those of that source
static void clear_matching(BreakpointType type, const char *source)
{
    if (!g_breakpoint_mgr)
    {
        return;
    }

    for (int h = 0; h < HASH_SIZE; h++)
    {
        BreakpointEntry *prev = NULL;
        BreakpointEntry *curr = g_breakpoint_mgr->buckets[h];
        while (curr)
        {
            BreakpointEntry *next = curr->next;
            if (curr->type == type &&
                (source == NULL || (curr->source != NULL && strcmp(curr->source, source) == 0)))
            {
                if (prev)
                {
                    prev->next = next;
                }
                else
                {
                    g_breakpoint_mgr->buckets[h] = next;
                }
                free(curr->condition);
                free(curr->hitCondition);
                free(curr->logMessage);
                free(curr->source);
                free(curr);
            }
            else
            {
                prev = curr;
            }
            curr = next;
        }
    }
    breakpoint_bitmap_rebuild();
}

/// @brief Clear only breakpoints of a specific type
/// @param type Breakpoint type to clear (BP_TYPE_USER, BP_TYPE_FUNCTION, etc.)
void bkpt_manager_clear_type(BreakpointType type)
{
    clear_matching(type, NULL);
}

void bkpt_manager_clear_source(const char *source)
{
    if (source != NULL)
    {
        clear_matching(BP_TYPE_USER, source);
    }
}

void bkpt_manager_set_source(uint16_t address, const char *source)
{
    if (!g_breakpoint_mgr || source == NULL)
    {
        return;
    }
    for (BreakpointEntry *e = g_breakpoint_mgr->buckets[hash_address(address)]; e; e = e->next)
    {
        if (e->address == address && e->type == BP_TYPE_USER && e->source == NULL)
        {
            e->source = strdup(source);
        }
    }
}

/// @brief Query breakpoints at address
/// @param address Memory address to query breakpoints from
/// @param matches Array to store matching breakpoints
/// @param matchCount Number of matching breakpoints
/// @return Number of matching entries
static int breakpoint_manager_check(uint16_t address, BreakpointEntry **matches[], int *match_count)
{
    int h = hash_address(address);
    BreakpointEntry *curr = g_breakpoint_mgr->buckets[h];

    BreakpointEntry *temp_list[10];
    int temp_count = 0;
    BreakpointEntry *user_list[10];
    int user_count = 0;

    while (curr)
    {
        // Only the breakpoints of the program that runs now: same address in another level
        // or another page table is other code, and so is other code at the same address in the
        // same page table (entry_code_matches).
        // The end of a step over or out of a call waits until that call is closed (cpu_calls.h).
        if (curr->address == address && entry_context_matches(curr) && entry_code_matches(curr) &&
            (curr->after_call == 0 ||
             !cpu_calls_open_from((int)CURR_LEVEL, bkpt_current_pcr(), curr->after_call)))
        {
            if (curr->type == BP_TYPE_TEMPORARY)
            {
                temp_list[temp_count++] = curr;
                if (temp_count >= 10)
                {
                    break;
                }
            }
            else
            {
                user_list[user_count++] = curr;
                if (user_count >= 10)
                {
                    break;
                }
            }
        }
        curr = curr->next;
    }

    if (temp_count > 0)
    {
        *matches = malloc(sizeof(BreakpointEntry *) * temp_count);
        if (!*matches)
        {
            *match_count = 0;
            return 0;
        }
        memcpy(*matches, temp_list, sizeof(BreakpointEntry *) * temp_count);
        *match_count = temp_count;
    }
    else if (user_count > 0)
    {
        *matches = malloc(sizeof(BreakpointEntry *) * user_count);
        if (!*matches)
        {
            *match_count = 0;
            return 0;
        }
        memcpy(*matches, user_list, sizeof(BreakpointEntry *) * user_count);
        *match_count = user_count;
    }
    else
    {
        *matches = NULL;
        *match_count = 0;
    }

    return *match_count;
}

/// @brief Check if the current program counter (PC) matches any breakpoints.
/// @return BreakpointType
/// @note Check if the current program counter (PC) matches any breakpoints.
int bkpt_check_hit(void)
{

    // Auto-initialize the breakpoint manager if it is not initialized
    if (g_breakpoint_mgr == NULL)
    {
        bkpt_manager_init();
    }

    BreakpointEntry **hits;
    int hit_count;
    BreakpointType bt_type = BT_NONE;
    bool temporary_hit = false;
    uint16_t pc = gPC;

    // Check for single step
    // An instruction has run since the step was armed (this check runs after each one); the
    // step ends when the next instruction to run is one of the program the step belongs to.
    if (g_breakpoint_mgr->step_count > 0 &&
        context_matches(g_breakpoint_mgr->step_pil, g_breakpoint_mgr->step_pcr))
    {
        g_breakpoint_mgr->step_count--;
        if (g_breakpoint_mgr->step_count == 0)
        {
            g_breakpoint_step_pending = 0;
            cpu_set_stop_reason(STOP_REASON_STEP);
            cpu_set_run_mode(CPU_BREAKPOINT);
            return STOP_REASON_STEP;
        }
    }

    // Check for breakpoints
    if (breakpoint_manager_check(pc, &hits, &hit_count))
    {
        for (int i = 0; i < hit_count; i++)
        {
            BreakpointEntry *bp = hits[i];

            // Evaluate condition expression
            bool condition_ok = true;
            if (bp->condition)
            {
                const char *err = NULL;
                condition_ok = expr_eval_condition(bp->condition, &err);
                if (err)
                {
                    LOG(LOG_CAT_DAP, LOG_WARN, "Breakpoint condition error at %06o: %s (expr: %s)",
                        pc, err, bp->condition);
                    condition_ok = false;
                }
            }
            // counted only when the condition is true: "the third time A is 0"
            if (condition_ok && count_hit(bp))
            {
                if (bp->logMessage)
                {
                    // a logpoint does not stop: its text goes to the debugger (which
                    // replaces each {NAME} by its value and sends it to the client)
                    LOG(LOG_CAT_DAP, LOG_INFO, "[LOGPOINT] %s", bp->logMessage);
                    if (s_log_hook)
                    {
                        s_log_hook(bp->logMessage);
                    }
                }
                else
                {
                    // Trigger stop event with proper reason based on breakpoint type
                    bt_type = bp->type;
                    CpuStopReason sr = (bp->type == BP_TYPE_TEMPORARY)
                                           ? STOP_REASON_STEP
                                           : stop_reason_from_breakpoint(bp->type);
                    cpu_set_stop_reason(sr);
                    cpu_set_run_mode(CPU_BREAKPOINT);
                    // The session's program is the one that stops first, when the
                    // session asked for that (bkpt_program_set): from now on the user
                    // breakpoints fire only on this level with this PCR.
                    if (bp->type != BP_TYPE_TEMPORARY && g_breakpoint_mgr->program_from_first_stop)
                    {
                        g_breakpoint_mgr->program_pil = (int8_t)CURR_LEVEL;
                        g_breakpoint_mgr->program_pcr = bkpt_current_pcr();
                        g_breakpoint_mgr->program_from_first_stop = false;
                    }
                    // Record hit address for DAP hitBreakpointIds
                    g_breakpoint_mgr->last_hit_address = pc;
                    g_breakpoint_mgr->last_hit_valid = true;
                }

                if (bp->type == BP_TYPE_TEMPORARY)
                {
                    temporary_hit = true;
                }
            }
        }
        free(hits); // free list
        // A temporary breakpoint is one end of a step; a step can arm more than one (a call
        // comes back at its link or one word after it). The step is over when one of them
        // fires, and also when another breakpoint stops the run first (a user breakpoint
        // inside the called routine): either way all of them go, as one left armed would end
        // a later run where it is (BUGS.md D3). A logpoint does not stop, so it leaves them.
        // Removed after the loop: the removal frees the entries the list points to.
        if (temporary_hit || bt_type != BT_NONE)
        {
            bkpt_step_end();
        }
    }

    return bt_type;
}

/// @brief Convert breakpoint type to stop reason
/// @param t Breakpoint type
/// @return Stop reason
static CpuStopReason stop_reason_from_breakpoint(BreakpointType t)
{
    switch (t)
    {
    case BP_TYPE_USER:
        return STOP_REASON_BREAKPOINT;
    case BP_TYPE_FUNCTION:
        return STOP_REASON_FUNCTION_BREAKPOINT;
    case BP_TYPE_DATA:
        return STOP_REASON_DATA_BREAKPOINT;
    case BP_TYPE_INSTRUCTION:
        return STOP_REASON_INSTRUCTION_BREAKPOINT;
    default:
        return STOP_REASON_BREAKPOINT;
    }
}

/// @brief Get the address of the last breakpoint hit
/// @param address Pointer to store the hit address
/// @return true if a breakpoint was recently hit, false otherwise
bool bkpt_manager_get_last_hit(uint16_t *address)
{
    if (g_breakpoint_mgr && g_breakpoint_mgr->last_hit_valid)
    {
        if (address)
        {
            *address = g_breakpoint_mgr->last_hit_address;
        }
        g_breakpoint_mgr->last_hit_valid = false;
        return true;
    }
    return false;
}

//********** Watchpoints (memory access breakpoints) **********
//
// Performance design:
//   - watchpoint_bitmap[8192]: 1 bit per 16-bit address for O(1) fast rejection
//   - watchpoint_count: counter check is the first gate (zero = skip everything)
//   - watchpoint_check_slow(): only called when bitmap says this address has a WP
//   - Both bitmap and count are extern-visible for inlining in cpu.c hot path

static WatchpointEntry s_watchpoints[MAX_WATCHPOINTS];
int g_watchpoint_count = 0;
uint8_t g_watchpoint_bitmap[8192]; // 64K addresses, 1 bit each (8KB, fits L1)

/*
 * Ignore-count: skip the first N watchpoint hits before halting.  Set from the
 * CLI --watch-skip option.  Lets a watchpoint pass legitimate early writes to a
 * reused stack slot (e.g. csav storing a return address) and halt on a later
 * corrupting write instead.  Decremented on each would-trigger match.
 */
int g_watchpoint_skip_hits = 0;

/*
 * Value filter: when nonzero, a WRITE watchpoint only triggers if the value
 * being stored is >= watchpoint_min_value.  Set from --watch-min-value.  Lets a
 * watchpoint on a reused stack slot ignore legitimate text-range writes (csav
 * storing a return address) and halt only on an out-of-range value (a heap
 * pointer smashed into the return slot).  0 = disabled.
 */
int g_watchpoint_min_value = 0;

/// @brief Rebuild bitmap from active watchpoints (called after remove/clear)
static void watchpoint_bitmap_rebuild(void)
{
    memset(g_watchpoint_bitmap, 0, sizeof(g_watchpoint_bitmap));
    for (int i = 0; i < g_watchpoint_count; i++)
    {
        if (s_watchpoints[i].active)
        {
            g_watchpoint_bitmap[s_watchpoints[i].address >> 3] |=
                (1 << (s_watchpoints[i].address & 7));
        }
    }
}

/// @brief Add a watchpoint at a memory address
/// @param address Memory address to watch
/// @param type WATCH_READ, WATCH_WRITE, or WATCH_READWRITE
/// @param space WATCH_SPACE_ANY, WATCH_SPACE_ISPACE, or WATCH_SPACE_DSPACE
/// @param pil -1 for any PIL, 0-15 for specific PIL
/// @return 0 on success, -1 if full
int bkpt_watchpoint_add(uint16_t address, WatchpointType type, WatchpointSpace space, int8_t pil)
{
    /* Update existing watchpoint at same address+space+pil */
    for (int i = 0; i < g_watchpoint_count; i++)
    {
        if (s_watchpoints[i].active && s_watchpoints[i].address == address &&
            s_watchpoints[i].space == space && s_watchpoints[i].pil == pil)
        {
            s_watchpoints[i].type = type;
            return 0;
        }
    }
    if (g_watchpoint_count >= MAX_WATCHPOINTS)
    {
        return -1;
    }

    s_watchpoints[g_watchpoint_count].address = address;
    s_watchpoints[g_watchpoint_count].type = type;
    s_watchpoints[g_watchpoint_count].space = space;
    s_watchpoints[g_watchpoint_count].pil = pil;
    s_watchpoints[g_watchpoint_count].active = true;
    g_watchpoint_bitmap[address >> 3] |= (1 << (address & 7));
    g_watchpoint_count++;
    return 0;
}

/// @brief Remove watchpoint at address
void bkpt_watchpoint_remove(uint16_t address)
{
    for (int i = 0; i < g_watchpoint_count; i++)
    {
        if (s_watchpoints[i].active && s_watchpoints[i].address == address)
        {
            s_watchpoints[i] = s_watchpoints[g_watchpoint_count - 1];
            s_watchpoints[g_watchpoint_count - 1].active = false;
            g_watchpoint_count--;
            watchpoint_bitmap_rebuild();
            return;
        }
    }
}

/// @brief Slow-path watchpoint check (called only when bitmap indicates a match)
/// @param address Memory address being accessed
/// @param isWrite true if write, false if read
/// @param useAPT true if D-space access, false if I-space
/// @return 1 if watchpoint hit, 0 otherwise
int bkpt_watchpoint_check_slow(uint16_t address, bool is_write, bool use_apt)
{
    int8_t cur_pil = (int8_t)CURR_LEVEL;
    for (int i = 0; i < g_watchpoint_count; i++)
    {
        WatchpointEntry *w = &s_watchpoints[i];
        if (!w->active)
        {
            continue;
        }
        if (w->address != address)
        {
            continue;
        }
        if (w->pil >= 0 && w->pil != cur_pil)
        {
            continue;
        }
        if (w->space == WATCH_SPACE_ISPACE && use_apt)
        {
            continue;
        }
        if (w->space == WATCH_SPACE_DSPACE && !use_apt)
        {
            continue;
        }
        WatchpointType t = w->type;
        int matched = (t == WATCH_READWRITE) || (is_write && t == WATCH_WRITE) ||
                      (!is_write && t == WATCH_READ);
        if (matched)
        {
            /* Ignore-count: swallow the first N matches, halt after. */
            if (g_watchpoint_skip_hits > 0)
            {
                g_watchpoint_skip_hits--;
                return 0;
            }
            return 1;
        }
    }
    return 0;
}

/// @brief Legacy check (backward compat, no UseAPT)
int bkpt_watchpoint_check(uint16_t address, bool is_write)
{
    return bkpt_watchpoint_check_slow(address, is_write, false);
}

/// @brief Clear all watchpoints
void bkpt_watchpoint_clear(void)
{
    for (int i = 0; i < MAX_WATCHPOINTS; i++)
    {
        s_watchpoints[i].active = false;
    }
    g_watchpoint_count = 0;
    memset(g_watchpoint_bitmap, 0, sizeof(g_watchpoint_bitmap));
}

/// @brief Get number of active watchpoints
int bkpt_watchpoint_get_count(void)
{
    return g_watchpoint_count;
}

/// @brief Get watchpoint at index
int bkpt_watchpoint_get(int index, uint16_t *out_addr, int *out_type)
{
    if (index < 0 || index >= g_watchpoint_count)
    {
        return -1;
    }
    if (!s_watchpoints[index].active)
    {
        return -1;
    }
    *out_addr = s_watchpoints[index].address;
    *out_type = (int)s_watchpoints[index].type;
    return 0;
}

//********** Physical Watchpoints **********

static PhysicalWatchpointEntry phys_watchpoints[MAX_WATCHPOINTS];
int g_phys_watchpoint_count = 0; // non-static: read on cpu_mms.c hot path
uint8_t g_phys_watchpoint_pagemap[PHYS_WP_BITMAP_BYTES];

/// @brief Rebuild the physical-watchpoint page bitmap from active entries
static void phys_watchpoint_pagemap_rebuild(void)
{
    memset(g_phys_watchpoint_pagemap, 0, sizeof(g_phys_watchpoint_pagemap));
    for (int i = 0; i < g_phys_watchpoint_count; i++)
    {
        if (!phys_watchpoints[i].active)
        {
            continue;
        }
        uint32_t idx = (phys_watchpoints[i].address >> 10) & (PHYS_WP_BITMAP_BYTES * 8u - 1u);
        g_phys_watchpoint_pagemap[idx >> 3] |= (1u << (idx & 7u));
    }
}

/// @brief Add a physical memory watchpoint
int bkpt_phys_watchpoint_add(uint32_t address, WatchpointType type, int8_t pil)
{
    for (int i = 0; i < g_phys_watchpoint_count; i++)
    {
        if (phys_watchpoints[i].active && phys_watchpoints[i].address == address &&
            phys_watchpoints[i].pil == pil)
        {
            phys_watchpoints[i].type = type;
            return 0;
        }
    }
    if (g_phys_watchpoint_count >= MAX_WATCHPOINTS)
    {
        return -1;
    }

    phys_watchpoints[g_phys_watchpoint_count].address = address;
    phys_watchpoints[g_phys_watchpoint_count].type = type;
    phys_watchpoints[g_phys_watchpoint_count].pil = pil;
    phys_watchpoints[g_phys_watchpoint_count].active = true;
    g_phys_watchpoint_count++;
    uint32_t idx = (address >> 10) & (PHYS_WP_BITMAP_BYTES * 8u - 1u);
    g_phys_watchpoint_pagemap[idx >> 3] |= (1u << (idx & 7u));
    return 0;
}

/// @brief Remove physical watchpoint at address
void bkpt_phys_watchpoint_remove(uint32_t address)
{
    for (int i = 0; i < g_phys_watchpoint_count; i++)
    {
        if (phys_watchpoints[i].active && phys_watchpoints[i].address == address)
        {
            phys_watchpoints[i] = phys_watchpoints[g_phys_watchpoint_count - 1];
            phys_watchpoints[g_phys_watchpoint_count - 1].active = false;
            g_phys_watchpoint_count--;
            phys_watchpoint_pagemap_rebuild();
            return;
        }
    }
}

/// @brief Check if a physical memory access hits a watchpoint (with PIL check)
int bkpt_phys_watchpoint_check(uint32_t address, bool is_write)
{
    int8_t cur_pil = (int8_t)CURR_LEVEL;
    for (int i = 0; i < g_phys_watchpoint_count; i++)
    {
        if (!phys_watchpoints[i].active)
        {
            continue;
        }
        if (phys_watchpoints[i].address != address)
        {
            continue;
        }
        if (phys_watchpoints[i].pil >= 0 && phys_watchpoints[i].pil != cur_pil)
        {
            continue;
        }
        WatchpointType t = phys_watchpoints[i].type;
        if (t == WATCH_READWRITE)
        {
            return 1;
        }
        if (is_write && (t == WATCH_WRITE))
        {
            return 1;
        }
        if (!is_write && (t == WATCH_READ))
        {
            return 1;
        }
    }
    return 0;
}

/// @brief Clear all physical watchpoints
void bkpt_phys_watchpoint_clear(void)
{
    for (int i = 0; i < MAX_WATCHPOINTS; i++)
    {
        phys_watchpoints[i].active = false;
    }
    g_phys_watchpoint_count = 0;
    memset(g_phys_watchpoint_pagemap, 0, sizeof(g_phys_watchpoint_pagemap));
}

/// @brief Get number of active physical watchpoints
int bkpt_phys_watchpoint_get_count(void)
{
    return g_phys_watchpoint_count;
}

/// @brief Get physical watchpoint at index
int bkpt_phys_watchpoint_get(int index, uint32_t *out_addr, int *out_type)
{
    if (index < 0 || index >= g_phys_watchpoint_count)
    {
        return -1;
    }
    if (!phys_watchpoints[index].active)
    {
        return -1;
    }
    *out_addr = phys_watchpoints[index].address;
    *out_type = (int)phys_watchpoints[index].type;
    return 0;
}
