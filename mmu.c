#include "mmu.h"
#include <stdlib.h>
#include <stdio.h>

/* ============================================================
 * Physical frame table (shared memory so multiple processes
 * could inspect it — kept consistent with Phase 1 SHM design)
 * ============================================================ */
static Frame *frames       = NULL;
static int    shm_frame_id = -1;

/* Pointer to the scheduler's local process array (set by init_mmu).
   When NULL (scheduler manages processes locally), the MMU uses the
   PCB pointers passed directly into each function call.              */
struct Process *pcb_list = NULL;

static FILE *mem_log_file = NULL;

/* NRU periodic R-bit clearing */
static int nru_k           = 1;
static int quantum_counter = 0;

/* ============================================================
 * Accessors
 * ============================================================ */
FILE *get_mem_log(void) { return mem_log_file; }
void  set_nru_k(int k)  { nru_k = (k > 0) ? k : 1; }

/* ============================================================
 * Binary-print helper (no leading zeros, min 1 digit)
 * ============================================================ */
static void print_binary(FILE *f, int value) {
    if (value == 0) { fprintf(f, "0"); return; }
    char buf[32];
    int  pos = 0;
    unsigned int v = (unsigned int)value;
    while (v > 0) { buf[pos++] = '0' + (v & 1); v >>= 1; }
    for (int i = pos - 1; i >= 0; i--) fprintf(f, "%c", buf[i]);
}

/* ============================================================
 * init_mmu
 * ============================================================ */
void init_mmu(struct Process *process_list_ptr) {
    pcb_list = process_list_ptr;   /* may be NULL */

    shm_frame_id = shmget(SHM_FRAME_KEY, sizeof(Frame) * NUM_FRAMES,
                          IPC_CREAT | 0666);
    if (shm_frame_id == -1) { perror("shmget frames"); exit(1); }

    frames = (Frame *)shmat(shm_frame_id, NULL, 0);
    if (frames == (void *)-1) { perror("shmat frames"); exit(1); }

    for (int i = 0; i < NUM_FRAMES; i++) {
        frames[i].pid           = -1;
        frames[i].page_num      = -1;
        frames[i].is_page_table = false;
    }

    mem_log_file = fopen("memory.log", "w");
    if (!mem_log_file) { perror("fopen memory.log"); exit(1); }
    fprintf(mem_log_file, "#Memory Log Started\n");
    fflush(mem_log_file);
}

/* ============================================================
 * destroy_mmu
 * ============================================================ */
void destroy_mmu(void) {
    if (mem_log_file) { fclose(mem_log_file); mem_log_file = NULL; }
    if (frames)        shmdt(frames);
    if (shm_frame_id != -1) shmctl(shm_frame_id, IPC_RMID, NULL);
}

/* ============================================================
 * clear_reference_bits — called every K quantums
 * ============================================================ */
void clear_reference_bits(void) {
    for (int i = 0; i < NUM_FRAMES; i++) {
        if (frames[i].pid == -1 || frames[i].is_page_table) continue;
        /* We rely on the PCB pointer passed in from the scheduler.
           frames[i].pid is the UID; find the owning PCB.            */
        /* NOTE: The scheduler stores per-process page tables locally.
           The MMU can only clear R bits if it has a pointer to them.
           The MMU frame table stores pid+page_num so the scheduler
           must expose the page table via pcb_list OR call
           clear_reference_bits_ext (see below).                      */
        /* Cleared via pcb_list if non-NULL: */
        if (pcb_list) {
            int pid  = frames[i].pid;
            int page = frames[i].page_num;
            struct Process *owner = &pcb_list[pid - 1];
            if (page >= 0 && page < owner->page_table_size)
                owner->page_table[page].reference = false;
        }
    }
}

/* ============================================================
 * clear_reference_bits_via_table
 *
 * Alternative entry point used by the scheduler when it manages
 * process PCBs locally (pcb_list is NULL).  The scheduler passes
 * a lookup function that maps UID → Process*.
 *
 * For simplicity the scheduler calls this variant directly.
 * ============================================================ */
void clear_reference_bits_via_table(struct Process **table, int table_size) {
    for (int i = 0; i < NUM_FRAMES; i++) {
        if (frames[i].pid == -1 || frames[i].is_page_table) continue;
        int uid = frames[i].pid;
        if (uid < 1 || uid > table_size) continue;
        struct Process *owner = table[uid - 1];
        if (!owner) continue;
        int page = frames[i].page_num;
        if (page >= 0 && page < owner->page_table_size)
            owner->page_table[page].reference = false;
    }
}

/* ============================================================
 * notify_quantum_elapsed
 * ============================================================ */
void notify_quantum_elapsed(void) {
    quantum_counter++;
    if (quantum_counter >= nru_k) {
        quantum_counter = 0;
        clear_reference_bits();   /* works only if pcb_list != NULL */
    }
}

/* ============================================================
 * NRU victim selection
 * Classes: 0(R=0,M=0), 1(R=0,M=1), 2(R=1,M=0), 3(R=1,M=1)
 * Scan ascending; evict first in lowest non-empty class.
 * Page-table frames excluded.
 * Returns frame index, or -1 if none available.
 * out_dirty: set to true if the chosen victim is dirty.
 * ============================================================ */
static int nru_victim_with_pcb(struct Process **table, int table_size,
                                bool *out_dirty) {
    int best_frame = -1;
    int best_class =  4;

    for (int i = 0; i < NUM_FRAMES; i++) {
        if (frames[i].pid == -1 || frames[i].is_page_table) continue;

        int uid = frames[i].pid;
        if (uid < 1 || uid > table_size) continue;
        struct Process *owner = table[uid - 1];
        if (!owner) continue;

        int page = frames[i].page_num;
        if (page < 0 || page >= owner->page_table_size) continue;

        bool r   = owner->page_table[page].reference;
        bool m   = owner->page_table[page].dirty;
        int  cls = (r ? 2 : 0) + (m ? 1 : 0);

        if (cls < best_class) {
            best_class  = cls;
            best_frame  = i;
            *out_dirty  = m;
            if (best_class == 0) break;   /* optimal; can't improve */
        }
    }
    return best_frame;
}

/* Legacy victim (uses pcb_list; kept for allocate_frame).  */
static int nru_victim(bool *out_dirty) {
    int best_frame = -1;
    int best_class =  4;
    *out_dirty     = false;

    for (int i = 0; i < NUM_FRAMES; i++) {
        if (frames[i].pid == -1 || frames[i].is_page_table) continue;
        if (!pcb_list) continue;

        int pid  = frames[i].pid;
        int page = frames[i].page_num;
        struct Process *owner = &pcb_list[pid - 1];

        bool r   = owner->page_table[page].reference;
        bool m   = owner->page_table[page].dirty;
        int  cls = (r ? 2 : 0) + (m ? 1 : 0);

        if (cls < best_class) {
            best_class  = cls;
            best_frame  = i;
            *out_dirty  = m;
            if (best_class == 0) break;
        }
    }
    return best_frame;
}

/* ============================================================
 * peek_victim_dirty
 *
 * Exposed so the scheduler can check whether the next NRU
 * victim would be dirty BEFORE actually faulting, to set the
 * correct io_completion_time (10 ticks for clean, 20 for dirty).
 * ============================================================ */
bool peek_victim_dirty(struct Process **table, int table_size) {
    /* Is there a free frame? If so, no victim needed → not dirty. */
    for (int i = 0; i < NUM_FRAMES; i++)
        if (frames[i].pid == -1) return false;

    bool dirty = false;
    nru_victim_with_pcb(table, table_size, &dirty);
    return dirty;
}

/* ============================================================
 * Internal evict helper — evicts victim frame, logs swap-out.
 * Returns the freed frame index.
 * ============================================================ */
static int evict_nru_victim(struct Process **table, int table_size) {
    bool dirty      = false;
    int  victim_idx = nru_victim_with_pcb(table, table_size, &dirty);

    if (victim_idx == -1) {
        fprintf(stderr, "FATAL: no evictable frame found\n");
        exit(1);
    }

    int uid  = frames[victim_idx].pid;
    int page = frames[victim_idx].page_num;
    struct Process *victim_pcb = (table && uid >= 1 && uid <= table_size)
                                  ? table[uid - 1] : NULL;

    if (victim_pcb && victim_pcb->page_table[page].dirty) {
        fprintf(mem_log_file, "Swapping out page %d to disk\n", victim_idx);
        fflush(mem_log_file);
        victim_pcb->page_table[page].dirty = false;
    }

    if (victim_pcb) {
        victim_pcb->page_table[page].valid        = false;
        victim_pcb->page_table[page].frame_number = -1;
        victim_pcb->page_table[page].reference    = false;
    }

    return victim_idx;
}

/* ============================================================
 * allocate_frame
 *
 * General version: logs "Free Physical page X allocated" for
 * normal page faults.
 * ============================================================ */
int allocate_frame(int pid, int page_num, bool is_page_table) {
    /* 1. Try a free frame first. */
    for (int i = 0; i < NUM_FRAMES; i++) {
        if (frames[i].pid == -1) {
            frames[i].pid           = pid;
            frames[i].page_num      = page_num;
            frames[i].is_page_table = is_page_table;
            if (!is_page_table) {
                fprintf(mem_log_file, "Free Physical page %d allocated\n", i);
                fflush(mem_log_file);
            }
            return i;
        }
    }

    /* 2. NRU eviction (pcb_list path). */
    bool dirty      = false;
    int  victim_idx = nru_victim(&dirty);
    if (victim_idx == -1) { fprintf(stderr, "FATAL: no evictable frame\n"); exit(1); }

    int  v_pid  = frames[victim_idx].pid;
    int  v_page = frames[victim_idx].page_num;
    struct Process *v_pcb = pcb_list ? &pcb_list[v_pid - 1] : NULL;

    if (v_pcb && v_pcb->page_table[v_page].dirty) {
        fprintf(mem_log_file, "Swapping out page %d to disk\n", victim_idx);
        fflush(mem_log_file);
        v_pcb->page_table[v_page].dirty        = false;
        v_pcb->page_table[v_page].valid        = false;
        v_pcb->page_table[v_page].frame_number = -1;
        v_pcb->page_table[v_page].reference    = false;
    } else if (v_pcb) {
        v_pcb->page_table[v_page].valid        = false;
        v_pcb->page_table[v_page].frame_number = -1;
        v_pcb->page_table[v_page].reference    = false;
    }

    frames[victim_idx].pid           = pid;
    frames[victim_idx].page_num      = page_num;
    frames[victim_idx].is_page_table = is_page_table;
    return victim_idx;
}

/* ============================================================
 * allocate_frame_silent
 *
 * Used for startup allocation (page-table frame + page 0):
 * no "Free Physical page" log entry emitted (per spec §9).
 * ============================================================ */
int allocate_frame_silent(int pid, int page_num, bool is_page_table) {
    for (int i = 0; i < NUM_FRAMES; i++) {
        if (frames[i].pid == -1) {
            frames[i].pid           = pid;
            frames[i].page_num      = page_num;
            frames[i].is_page_table = is_page_table;
            return i;
        }
    }
    /* NRU eviction (silent — no "Free Physical page" log) */
    bool dirty      = false;
    int  victim_idx = nru_victim(&dirty);
    if (victim_idx == -1) { fprintf(stderr, "FATAL: no evictable frame\n"); exit(1); }

    int  v_pid  = frames[victim_idx].pid;
    int  v_page = frames[victim_idx].page_num;
    struct Process *v_pcb = pcb_list ? &pcb_list[v_pid - 1] : NULL;

    if (v_pcb && v_pcb->page_table[v_page].dirty) {
        fprintf(mem_log_file, "Swapping out page %d to disk\n", victim_idx);
        fflush(mem_log_file);
        v_pcb->page_table[v_page].dirty        = false;
    }
    if (v_pcb) {
        v_pcb->page_table[v_page].valid        = false;
        v_pcb->page_table[v_page].frame_number = -1;
        v_pcb->page_table[v_page].reference    = false;
    }

    frames[victim_idx].pid           = pid;
    frames[victim_idx].page_num      = page_num;
    frames[victim_idx].is_page_table = is_page_table;
    return victim_idx;
}

/* ============================================================
 * allocate_frame_ext
 *
 * Version used by the scheduler when it manages PCBs locally
 * (pcb_list == NULL). The scheduler passes its own process table.
 * ============================================================ */
int allocate_frame_ext(int pid, int page_num, bool is_page_table,
                       struct Process **table, int table_size) {
    /* 1. Free frame first. */
    for (int i = 0; i < NUM_FRAMES; i++) {
        if (frames[i].pid == -1) {
            frames[i].pid           = pid;
            frames[i].page_num      = page_num;
            frames[i].is_page_table = is_page_table;
            if (!is_page_table) {
                fprintf(mem_log_file, "Free Physical page %d allocated\n", i);
                fflush(mem_log_file);
            }
            return i;
        }
    }

    /* 2. NRU eviction. */
    int frame_idx = evict_nru_victim(table, table_size);

    frames[frame_idx].pid           = pid;
    frames[frame_idx].page_num      = page_num;
    frames[frame_idx].is_page_table = is_page_table;
    return frame_idx;
}

/* ============================================================
 * mmu_request
 *
 * Checks whether the virtual page is resident.
 * Returns 0 for a hit, 1 for a page fault.
 * On hit: sets R bit (and M bit for writes).
 * On miss: logs "PageFault upon VA <binary> from process <uid>"
 *          and records faulty_addr in the PCB.
 * ============================================================ */
int mmu_request(struct Process *pcb, int logical_addr, char type, int current_time) {
    int page_num = logical_addr / PAGE_SIZE;

    if (page_num < 0 || page_num >= pcb->page_table_size) {
        fprintf(stderr, "MMU: out-of-range VA %d (page %d) for process %d\n",
                logical_addr, page_num, pcb->UID);
        return 0;   /* treat as no-op */
    }

    if (pcb->page_table[page_num].valid) {
        /* ---- Page Hit ---- */
        pcb->page_table[page_num].reference = true;
        if (type == 'w' || type == 'W')
            pcb->page_table[page_num].dirty = true;
        return 0;
    }

    /* ---- Page Fault ---- */
    fprintf(mem_log_file, "PageFault upon VA ");
    print_binary(mem_log_file, logical_addr);
    fprintf(mem_log_file, " from process %d\n", pcb->UID);
    fflush(mem_log_file);

    pcb->faulty_addr      = logical_addr;
    pcb->next_req_type    = type;   /* remember access type for M-bit after load */
    return 1;
}

/* ============================================================
 * resolve_page_fault
 *
 * Called by check_blocked() when disk I/O completes.
 * Allocates a frame (possibly evicting a victim), updates the
 * page-table entry, and writes the load event to memory.log.
 *
 * table / table_size: scheduler's local process table; used by
 * allocate_frame_ext so NRU victim selection works correctly
 * even when pcb_list is NULL (scheduler manages PCBs locally).
 * ============================================================ */
void resolve_page_fault(struct Process *pcb, int current_time,
                        struct Process **table, int table_size) {
    int page_num = pcb->faulty_addr / PAGE_SIZE;

    /* Use the extended allocator that takes the caller's process table
       so NRU eviction works regardless of whether pcb_list is set.   */
    int frame = allocate_frame_ext(pcb->UID, page_num, false, table, table_size);

    pcb->page_table[page_num].frame_number = frame;
    pcb->page_table[page_num].valid        = true;
    pcb->page_table[page_num].reference    = true;
    /* Set dirty if the access that caused the fault was a write. */
    pcb->page_table[page_num].dirty =
        (pcb->next_req_type == 'w' || pcb->next_req_type == 'W');

    int disk_addr = pcb->DISK_BASE + page_num;

    fprintf(mem_log_file,
            "At time %d disk address %d for process %d is loaded into memory page %d.\n",
            current_time, disk_addr, pcb->UID, frame);
    fflush(mem_log_file);

    /* Advance to the next request in the file now that this one is served. */
    load_next_request(pcb);
}