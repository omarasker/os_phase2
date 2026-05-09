#pragma once
#include "headers.h"

/* Forward declaration */
void load_next_request(struct Process *p);

/* ============================================================
 * MMU lifecycle
 * ============================================================ */

/* Initialise MMU shared memory and memory.log.
   process_list_ptr: pointer to scheduler's process array (may be NULL
   when the scheduler manages PCBs locally).                          */
void init_mmu(struct Process *process_list_ptr);

/* Release MMU shared memory and close memory.log.                   */
void destroy_mmu(void);

/* ============================================================
 * Core MMU operations
 * ============================================================ */

/* Handle a memory access.
   Returns 0 for a page hit, 1 for a page fault.
   On fault: logs the fault line and sets pcb->faulty_addr.          */
int mmu_request(struct Process *process, int logical_addr,
                char type, int current_time);

/* Called when disk I/O completes: allocates a frame, updates the
   page table, and logs the load event.
   table / table_size: the scheduler's local process table used by
   allocate_frame_ext for correct NRU victim selection.             */
void resolve_page_fault(struct Process *process, int current_time,
                        struct Process **table, int table_size);

/* ============================================================
 * Frame allocation
 * ============================================================ */

/* Allocate a frame; logs "Free Physical page X allocated" for data
   pages, or "Swapping out page X" when NRU eviction is needed.
   is_page_table=true exempts the frame from replacement.            */
int allocate_frame(int pid, int page_num, bool is_page_table);

/* Silent version used at process startup (no log output).           */
int allocate_frame_silent(int pid, int page_num, bool is_page_table);

/* Extended version for when the scheduler manages PCBs locally:
   table[uid-1] → Process*.                                          */
int allocate_frame_ext(int pid, int page_num, bool is_page_table,
                       struct Process **table, int table_size);

/* ============================================================
 * NRU helpers
 * ============================================================ */

/* Set K (number of quantums between R-bit clears).                  */
void set_nru_k(int k);

/* Called by the scheduler after every quantum completes.
   Internally increments a counter and clears R bits every K calls.  */
void notify_quantum_elapsed(void);

/* Clear R bits of all resident DATA frames (uses pcb_list).         */
void clear_reference_bits(void);

/* Clear R bits using the scheduler's local process table.           */
void clear_reference_bits_via_table(struct Process **table, int table_size);

/* Returns true if the next NRU victim (if any) is dirty.
   Used by the scheduler to compute the correct io_completion_time
   before blocking a faulting process.                               */
bool peek_victim_dirty(struct Process **table, int table_size);

/* ============================================================
 * Misc
 * ============================================================ */
FILE *get_mem_log(void);