#include "headers.h"
#include "PriQueue.h"
#include "mmu.h"
#include <math.h>
#include <limits.h>
#define LOG_FILE_NAME  "scheduler.log"
#define PERF_FILE_NAME "scheduler.perf"

int msg_id;
struct PriQueue ready_queue;
int clk;
FILE* log_file = NULL;
int semsyncid, semsyncid2;

/* ============================================================
 * RR ready queue — FIFO linked list
 * ============================================================ */
struct rr_qnode {
    struct Process* process;
    struct rr_qnode* next;
};
static struct rr_qnode* rr_front = NULL;
static struct rr_qnode* rr_tail  = NULL;

static void enqueue_rr(struct Process* p) {
    struct rr_qnode* n = (struct rr_qnode*)malloc(sizeof(struct rr_qnode));
    if (!n) return;
    n->process = p;
    n->next    = NULL;
    if (rr_tail) rr_tail->next = n;
    else         rr_front      = n;
    rr_tail = n;
}

static struct Process* dequeue_rr(void) {
    if (!rr_front) return NULL;
    struct rr_qnode* n = rr_front;
    struct Process*  p = n->process;
    rr_front = rr_front->next;
    if (!rr_front) rr_tail = NULL;
    free(n);
    return p;
}

static struct Process* peek_rr(void) {
    return rr_front ? rr_front->process : NULL;
}

static int is_empty_rr(void) { return rr_front == NULL; }

/* ============================================================
 * Blocked queue — processes waiting for disk I/O
 * ============================================================ */
static struct rr_qnode* blocked_front = NULL;
static struct rr_qnode* blocked_tail  = NULL;

static void enqueue_blocked(struct Process* p) {
    struct rr_qnode* n = (struct rr_qnode*)malloc(sizeof(struct rr_qnode));
    if (!n) return;
    n->process = p;
    n->next    = NULL;
    if (blocked_tail) blocked_tail->next = n;
    else              blocked_front      = n;
    blocked_tail = n;
}

/* check_blocked is defined after process_table (see below). */
static void check_blocked(void);

/* ============================================================
 * Global process table — needed by MMU and request-file logic.
 * Filled when processes arrive via the message queue.
 * ============================================================ */
#define MAX_PROCESSES 256
static struct Process* process_table[MAX_PROCESSES]; /* indexed by UID (= id) */
static int             process_count = 0;

/* ============================================================
 * Request-file helpers
 * ============================================================ */

/* Open the request file for a process and pre-load the first request. */
static void open_request_file(struct Process* p) {
    char fname[64];
    snprintf(fname, sizeof(fname), "request_%d.txt", p->UID);
    p->request_file = fopen(fname, "r");
    if (!p->request_file) {
        /* No request file — that is fine; process makes no memory requests. */
        p->has_pending_req  = 0;
        p->requests_finished = 1;
        return;
    }
    p->has_pending_req   = 0;
    p->requests_finished = 0;
    load_next_request(p);
}

/* Read the next line from the request file and store it in the PCB. */
void load_next_request(struct Process* p) {
    if (!p->request_file) return;

    char line[128];
    while (fgets(line, sizeof(line), p->request_file)) {
        /* Skip comment and blank lines */
        char* ptr = line;
        while (*ptr == ' ' || *ptr == '\t') ptr++;
        if (*ptr == '#' || *ptr == '\n' || *ptr == '\r' || *ptr == '\0')
            continue;

        int   req_time, req_addr;
        char  req_type;
        if (sscanf(ptr, "%d %d %c", &req_time, &req_addr, &req_type) == 3) {
            p->next_req_time  = req_time;
            p->next_req_addr  = req_addr;
            p->next_req_type  = req_type;
            p->has_pending_req = 1;
            return;
        }
    }
    /* EOF reached */
    p->has_pending_req   = 0;
    p->requests_finished = 1;
}

/* ============================================================
 * check_blocked — defined here (after process_table) so it can
 * pass process_table to resolve_page_fault for correct NRU.
 * ============================================================ */
static void check_blocked(void) {
    struct rr_qnode* prev = NULL;
    struct rr_qnode* cur  = blocked_front;

    while (cur) {
        struct Process* p = cur->process;

        if (clk >= p->io_completion_time) {
            /* Disk I/O done — load the page and wake the process. */
            resolve_page_fault(p, clk, process_table, MAX_PROCESSES);

            p->state = READY;
            enqueue_rr(p);

            /* Remove node from blocked list. */
            if (prev) prev->next      = cur->next;
            else      blocked_front   = cur->next;
            if (cur == blocked_tail)  blocked_tail = prev;

            struct rr_qnode* tmp = cur;
            cur = cur->next;
            free(tmp);
            continue;
        }
        prev = cur;
        cur  = cur->next;
    }
}

/* ============================================================
 * Per-process startup: allocate page-table frame + load page 0.
 * Per spec §9: this takes no extra simulated time.
 * ============================================================ */
static void mmu_start_process(struct Process* p) {
    /* Allocate page-table frame (exempted from NRU replacement). */
    allocate_frame_silent(p->UID, -1, true);

    /* Allocate frame for virtual page 0 (the first code/data page). */
    int frame0 = allocate_frame_silent(p->UID, 0, false);

    /* Update page-table entry for page 0. */
    p->page_table[0].frame_number = frame0;
    p->page_table[0].valid        = true;
    p->page_table[0].reference    = true;
    p->page_table[0].dirty        = false;
}

/* ============================================================
 * RR time-slice length and NRU K parameter
 * ============================================================ */
int rr_quantum    = 1;
int nru_k_global  = 1;  /* set from argv[3]; used by RR() */

/* ============================================================
 * Performance counters
 * ============================================================ */
int   count_processes    = 0;
int   total_useful_time  = 0;
float total_waiting_time = 0;
float total_WTA          = 0;
float sum_squared_WTA    = 0;
int   max_finish_time    = 0;
int   first_arrival_time = INT_MAX;

/* ============================================================
 * Process lifecycle helpers
 * ============================================================ */
pid_t create_process(struct Process* p) {
    if (p->pid > 0) { kill(p->pid, SIGCONT); return p->pid; }
    pid_t pid = fork();
    if (pid == 0) {
        char remaining[10];
        sprintf(remaining, "%d", p->remaining_time);
        execl("./process.out", "process.out", remaining, NULL);
        exit(1);
    }
    p->pid = pid;
    return pid;
}

void stop_process(pid_t pid) { kill(pid, SIGSTOP); }

/* ============================================================
 * Scheduler log
 * ============================================================ */
void logProcessState(int time, int id, const char* state, struct Process* p) {
    if (!log_file) {
        log_file = fopen(LOG_FILE_NAME, "w");
        if (log_file)
            fprintf(log_file, "#At time x process y state arr w total z remain y wait k\n");
    }
    if (strcmp(state, "finished") == 0) {
        int   TA  = time - p->arrival_time;
        float WTA = (float)TA / p->running_time;

        count_processes++;
        max_finish_time    = time;
        total_waiting_time += p->waiting_time;
        total_useful_time  += p->running_time;
        total_WTA          += WTA;
        sum_squared_WTA    += WTA * WTA;

        fprintf(log_file,
                "At time %d process %d %s arr %d total %d remain %d wait %d TA %d WTA %.2f\n",
                time, id, state, p->arrival_time, p->running_time,
                p->remaining_time, p->waiting_time, TA, WTA);
    } else {
        fprintf(log_file,
                "At time %d process %d %s arr %d total %d remain %d wait %d\n",
                time, id, state, p->arrival_time, p->running_time,
                p->remaining_time, p->waiting_time);
    }
    fflush(log_file);
}

/* ============================================================
 * HPF — unchanged from Phase 1
 * ============================================================ */
void HPF(void) {
    static struct Process* current_process = NULL;
    static pid_t           current_pid     = -1;
    static int             last_clk        = -1;
    static int             dispatch_after  =  0;

    if (current_process != NULL && last_clk != -1 && clk > last_clk) {
        int ticks = clk - last_clk;
        for (int i = 0; i < ticks; i++) {
            int status;
            if (waitpid(current_pid, &status, WNOHANG) > 0) break;
            down(semsyncid);
            up(semsyncid2);
            current_process->remaining_time--;
            if (current_process->remaining_time <= 0) {
                current_process->remaining_time = 0;
                break;
            }
        }
    }
    last_clk = clk;

    struct msgbuff msg;
    while (msgrcv(msg_id, &msg, sizeof(struct Process), 0, IPC_NOWAIT) != -1) {
        struct Process* np = (struct Process*)malloc(sizeof(struct Process));
        memcpy(np, &msg.process, sizeof(struct Process));
        np->start_time = np->last_stop_time = np->finish_time = -1;
        np->remaining_time = np->running_time;
        np->pid = -1;
        if (np->arrival_time < first_arrival_time) first_arrival_time = np->arrival_time;
        enqueuePri(np, &ready_queue);
    }

    if (current_process == NULL) {
        if (clk < dispatch_after) return;
        if (!isEmptyPri(&ready_queue)) {
            struct Process* next = peekPri(&ready_queue);
            if (next->arrival_time > clk) return;
            current_process = dequeuePri(&ready_queue);
            if (current_process->start_time == -1) current_process->start_time = clk;
            current_process->waiting_time =
                (clk - current_process->arrival_time) -
                (current_process->running_time - current_process->remaining_time);
            current_process->state = 1;
            current_pid = create_process(current_process);
            logProcessState(clk, current_process->id,
                            current_process->start_time == clk ? "started" : "resumed",
                            current_process);
        }
    } else {
        int status;
        if (waitpid(current_pid, &status, WNOHANG) > 0 ||
            current_process->remaining_time <= 0) {
            current_process->remaining_time = 0;
            logProcessState(
                current_process->finish_time < 0 ? clk : current_process->finish_time,
                current_process->id, "finished", current_process);
            free(current_process);
            current_process = NULL;
            current_pid = -1;
            if (!isEmptyPri(&ready_queue)) dispatch_after = clk + 1;
            return;
        }
        if (!isEmptyPri(&ready_queue)) {
            struct Process* next = peekPri(&ready_queue);
            if (next->arrival_time <= clk &&
                next->priority    <  current_process->priority) {
                stop_process(current_pid);
                current_process->last_stop_time = clk;
                current_process->state = 2;
                logProcessState(clk, current_process->id, "stopped", current_process);
                enqueuePri(current_process, &ready_queue);
                current_process = NULL;
                current_pid     = -1;
                dispatch_after  = clk + 1;
            }
        }
    }
}

/* ============================================================
 * RR — with full NRU paging integration
 *
 * Invariants preserved:
 *  • 1-tick context-switch overhead (dispatch_after = clk + 1)
 *  • quantum_used tracks ticks consumed in the current slice
 *  • notify_quantum_elapsed() called after every completed quantum
 *  • mmu_request() checked before each CPU tick is consumed
 *  • page-faulting process is blocked; disk completes in 10 ticks
 *    (or 20 if victim was dirty), then check_blocked() wakes it
 * ============================================================ */
void RR(void) {
    static struct Process* current_process = NULL;
    static pid_t           current_pid     = -1;
    static int             last_clk        = -1;
    static int             quantum_used    =  0;
    static int             dispatch_after  =  0;
    static int             quantum_counter_rr = 0; /* counts completed quantums for K-timeout */
    static int             rr_nru_k        =  0;   /* set once from main's nru_k_global */

    /* Initialise rr_nru_k from global nru_k_global once. */
    if (rr_nru_k == 0) rr_nru_k = nru_k_global;

    /* ----------------------------------------------------------
     * 1. Wake any blocked processes whose disk I/O finished.
     * ---------------------------------------------------------- */
    check_blocked();

    /* ----------------------------------------------------------
     * 2. Drain new arrivals from the message queue.
     * ---------------------------------------------------------- */
    struct msgbuff msg;
    while (msgrcv(msg_id, &msg, sizeof(struct Process), 0, IPC_NOWAIT) != -1) {
        printf("Scheduler received a message at time %d\n", clk);

        struct Process* np = (struct Process*)malloc(sizeof(struct Process));
        memcpy(np, &msg.process, sizeof(struct Process));
        np->start_time       = -1;
        np->last_stop_time   = -1;
        np->finish_time      = -1;
        np->remaining_time   = np->running_time;
        np->pid              = -1;
        np->has_pending_req  = 0;
        np->requests_finished = 0;
        np->io_completion_time = 0;
        np->faulty_addr      = -1;
        np->cpu_ticks_consumed = 0;

        if (np->arrival_time < first_arrival_time)
            first_arrival_time = np->arrival_time;

        /* Allocate page table memory for this process. */
        np->page_table = (PageTableEntry*)calloc(np->MEM_LIMIT, sizeof(PageTableEntry));
        np->page_table_size = np->MEM_LIMIT;
        for (int i = 0; i < np->MEM_LIMIT; i++) {
            np->page_table[i].frame_number = -1;
            np->page_table[i].valid        = false;
            np->page_table[i].reference    = false;
            np->page_table[i].dirty        = false;
        }

        /* Register in our local process table (indexed by UID). */
        if (np->UID > 0 && np->UID <= MAX_PROCESSES)
            process_table[np->UID - 1] = np;
        process_count++;

        /* MMU startup: allocate page-table frame + load page 0. */
        mmu_start_process(np);

        /* Open the request file and pre-load first request. */
        open_request_file(np);

        printf("Process received: ID=%d UID=%d arrival=%d runtime=%d "
               "disk_base=%d mem_limit=%d\n",
               np->id, np->UID, np->arrival_time, np->running_time,
               np->DISK_BASE, np->MEM_LIMIT);

        enqueue_rr(np);
    }

    /* ----------------------------------------------------------
     * 3. Advance simulation: consume ticks for the running process.
     * ---------------------------------------------------------- */
    if (current_process != NULL && last_clk != -1 && clk > last_clk) {

        int t = last_clk;
        while (current_process != NULL && t < clk) {
            t++;

            /* --- Check for a pending memory request at this CPU tick --- */
            if (current_process->has_pending_req &&
                current_process->next_req_time == current_process->cpu_ticks_consumed) {

                int fault = mmu_request(current_process,
                                        current_process->next_req_addr,
                                        current_process->next_req_type,
                                        t);
                if (fault) {
                    /* Page fault — block the process.
                       Disk time = 10 ticks base; +10 more if victim was dirty
                       (the dirty-write-back is handled inside allocate_frame,
                        so we simply add 10 for the load plus up to 10 for
                        write-back; however since resolve_page_fault calls
                        allocate_frame, which already handles dirty eviction,
                        we conservatively set io_completion_time = t + 20 when
                        a dirty victim was selected.
                        For simplicity and correctness we always charge the
                        maximum 20 ticks when we cannot know yet if the victim
                        is dirty; the alternative is to peek — but the spec
                        says disk is accessed twice for a dirty victim so the
                        safe/correct implementation charges 20 ticks when a
                        victim is needed.
                        
                        SIMPLER CORRECT APPROACH used here:
                        resolve_page_fault is called at check_blocked time;
                        it calls allocate_frame which may log "Swapping out".
                        We set the blocking time to DISK_ACCESS_TIME (10) ticks
                        for a clean victim or DISK_ACCESS_TIME*2 (20) for dirty.
                        We determine dirtiness now via the NRU victim preview. */

                    /* Determine disk time:
                       - If a free frame exists: 1 disk access (load) = 10 ticks.
                       - If NRU must evict a clean victim: 1 access = 10 ticks.
                       - If NRU must evict a dirty victim: 2 accesses = 20 ticks. */
                    int disk_ticks = DISK_ACCESS_TIME; /* base: load page */
                    if (peek_victim_dirty(process_table, MAX_PROCESSES))
                        disk_ticks += DISK_ACCESS_TIME; /* extra write-back */

                    current_process->io_completion_time = t + disk_ticks;
                    current_process->state = BLOCKED;

                    /* Complete any pending semaphore handshake so the child
                       is back in its busy-wait loop (not blocked in semop)
                       before we send SIGSTOP.  Without this the child may be
                       blocked in down(semsyncid2) when stopped; when the next
                       process resets that semaphore to 0, the faulted child
                       can never unblock — causing a deadlock on resume. */
                    {
                        struct sembuf nb = {0, -1, IPC_NOWAIT};
                        if (semop(semsyncid, &nb, 1) == 0)
                            up(semsyncid2);  /* child returns to busy-wait */
                    }

                    /* Stop the OS process and remove from CPU. */
                    stop_process(current_pid);

                    logProcessState(t, current_process->id, "stopped", current_process);

                    enqueue_blocked(current_process);

                    current_process = NULL;
                    current_pid     = -1;
                    quantum_used    = 0;
                    /* cpu_ticks_consumed intentionally NOT reset — it persists
                       in the PCB so request timestamps fire at the correct
                       total-CPU-tick offset after the process resumes. */

                    /* Context-switch overhead applies when another process
                       is dispatched after the fault. */
                    dispatch_after = t + 1;
                    break; /* stop consuming ticks this cycle */
                }

                /* Hit — advance to next request in file. */
                load_next_request(current_process);
            }

            /* --- Consume one CPU tick --- */
            int status;
            if (waitpid(current_pid, &status, WNOHANG) > 0) break;

            down(semsyncid);
            up(semsyncid2);
            current_process->remaining_time--;
            current_process->cpu_ticks_consumed++;

            /* Process finished naturally. */
            if (current_process->remaining_time <= 0) {
                current_process->remaining_time = 0;
                break;
            }

            /* Quantum expired — preempt and re-enqueue. */
            if (quantum_used + 1 >= rr_quantum) {
                quantum_used++;
                /* K-quantum NRU R-bit clear using local process table. */
                quantum_counter_rr++;
                if (quantum_counter_rr >= rr_nru_k) {
                    quantum_counter_rr = 0;
                    clear_reference_bits_via_table(process_table, MAX_PROCESSES);
                }

                stop_process(current_pid);
                current_process->last_stop_time = t;
                current_process->state = READY;
                logProcessState(t, current_process->id, "stopped", current_process);

                enqueue_rr(current_process);
                current_process = NULL;
                current_pid     = -1;
                quantum_used    = 0;
                /* cpu_ticks_consumed stays in PCB — not reset on preemption */
                dispatch_after  = t + 1; /* 1-tick context-switch overhead */
                break;
            }

            quantum_used++;
        }
    }

    last_clk = clk;

    /* ----------------------------------------------------------
     * 4. No running process — dispatch next ready process.
     * ---------------------------------------------------------- */
    if (current_process == NULL) {
        if (clk < dispatch_after) return;

        if (!is_empty_rr()) {
            struct Process* next = peek_rr();
            if (next->arrival_time > clk) return;

            current_process = dequeue_rr();

            if (current_process->start_time == -1)
                current_process->start_time = clk;

            current_process->waiting_time =
                (clk - current_process->arrival_time) -
                (current_process->running_time - current_process->remaining_time);
            current_process->state = RUNNING;
            quantum_used  = 0;
            /* cpu_ticks_consumed persists in the PCB across preemptions
               so request-file timestamps (relative to total CPU time)
               fire at the correct moment after each resume. */
            current_pid   = create_process(current_process);

            logProcessState(clk, current_process->id,
                            current_process->start_time == clk ? "started" : "resumed",
                            current_process);
        }
        return;
    }

    /* ----------------------------------------------------------
     * 5. Running process: detect natural exit.
     * ---------------------------------------------------------- */
    {
        int   status;
        pid_t wr = waitpid(current_pid, &status, WNOHANG);

        if (wr > 0 || current_process->remaining_time <= 0) {
            printf("Process %d has finished\n", current_process->id);
            current_process->remaining_time = 0;

            logProcessState(
                current_process->finish_time < 0 ? clk : current_process->finish_time,
                current_process->id, "finished", current_process);

            /* Free page table. */
            if (current_process->page_table) {
                free(current_process->page_table);
                current_process->page_table = NULL;
            }
            if (current_process->request_file) {
                fclose(current_process->request_file);
                current_process->request_file = NULL;
            }

            free(current_process);
            current_process = NULL;
            current_pid     = -1;
            quantum_used    = 0;

            if (!is_empty_rr())
                dispatch_after = clk + 1; /* context-switch overhead */
        }
    }
}

/* ============================================================
 * Cleanup on signal
 * ============================================================ */
void cleanup_and_exit(int signum) {
    if (count_processes > 0) {
        FILE* pf = fopen(PERF_FILE_NAME, "w");
        if (pf) {
            int   total_time = (max_finish_time > 0 ? max_finish_time : clk)
                               - first_arrival_time;
            float cpu_util   = ((float)total_useful_time /
                                (total_time > 0 ? total_time : 1)) * 100.0f;
            float avg_wta    = total_WTA          / count_processes;
            float avg_wait   = total_waiting_time / count_processes;
            float variance   = (sum_squared_WTA / count_processes) - avg_wta * avg_wta;
            float std_wta    = variance > 0 ? sqrtf(variance) : 0;

            fprintf(pf, "CPU utilization = %.2f%%\n", cpu_util);
            fprintf(pf, "Avg WTA = %.2f\n",           avg_wta);
            fprintf(pf, "Avg Waiting = %.2f\n",       avg_wait);
            fprintf(pf, "Std WTA = %.2f\n",           std_wta);
            fclose(pf);
        }
    }
    destroy_mmu();
    destroyClk(true);
    exit(0);
}

/* ============================================================
 * main
 * ============================================================ */
int main(int argc, char* argv[]) {
    signal(SIGINT,  cleanup_and_exit);
    signal(SIGTERM, cleanup_and_exit);

    initClk();
    initPriQueue(&ready_queue);

    key_t msgKey = ftok("process_generator.c", 65);
    msg_id = msgget(msgKey, 0666);

    semsyncid  = semget(ftok("process_generator.c", 110), 1, IPC_CREAT | 0666);
    semsyncid2 = semget(ftok("process_generator.c", 111), 1, IPC_CREAT | 0666);

    /* argv[1]: algorithm (1=HPF, 2=RR)
       argv[2]: RR quantum
       argv[3]: NRU K value */
    int algo   = (argc > 1) ? atoi(argv[1]) : 1;
    rr_quantum   = (argc > 2) ? atoi(argv[2]) : 1;
    int nru_k    = (argc > 3) ? atoi(argv[3]) : 1;
    if (rr_quantum   <= 0) rr_quantum   = 1;
    if (nru_k        <= 0) nru_k        = 1;
    nru_k_global = nru_k;

    /* Initialise the MMU (shared frame array + memory.log). */
    init_mmu(NULL); /* process_list_ptr not used; processes managed locally */
    set_nru_k(nru_k);

    /* Main loop */
    while (1) {
        clk = getClk();
        if (algo == 1)      HPF();
        else if (algo == 2) RR();
        usleep(10000);
    }

    destroy_mmu();
    destroyClk(true);
    return 0;
}