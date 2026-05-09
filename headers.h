#ifndef HEADERS_H
#define HEADERS_H

#include <stdio.h>
#include <sys/types.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/sem.h>
#include <sys/msg.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <string.h>
#include <errno.h>

#define MAX_SIZE        100
#define SHKEY           300
#define MQKEY           400
#define SHM_FRAME_KEY   500
#define MEM_MEMORY_SIZE 512
#define PAGE_SIZE        16
#define NUM_FRAMES      (MEM_MEMORY_SIZE / PAGE_SIZE)   /* 32 */
#define DISK_ACCESS_TIME 10

/* --- PROCESS STATES --- */
#define READY      0
#define RUNNING    1
#define BLOCKED    2
#define FINISHED   3
#define WAITING_IO 4

typedef short bool;
#define true  1
#define false 0

/* ================= PAGE TABLE ENTRY ================= */
typedef struct {
    int  frame_number;   /* physical frame, -1 when not resident */
    bool valid;          /* 1 = page is in RAM                   */
    bool reference;      /* R bit — cleared every K quantums     */
    bool dirty;          /* M bit — set on write access          */
} PageTableEntry;

/* ================= PHYSICAL FRAME ================= */
typedef struct {
    int  pid;            /* UID of owning process, -1 = free     */
    int  page_num;       /* virtual page loaded here, -1 for PT  */
    bool is_page_table;  /* true = excluded from NRU replacement */
} Frame;

/* ================= PROCESS ================= */
struct Process {
    /* Identification */
    int  id;
    int  UID;            /* same as id; used as MMU key           */

    /* Scheduling fields */
    int  arrival_time;
    int  running_time;
    int  priority;
    int  remaining_time;
    int  finish_time;
    int  state;
    int  start_time;
    int  last_stop_time;
    int  waiting_time;

    /* Memory layout fields (from processes.txt) */
    int  MEMSIZE;        /* kept for backward compat              */
    int  DISK_BASE;      /* starting page number on disk          */
    int  MEM_LIMIT;      /* number of virtual pages               */

    /* Page table — heap-allocated in scheduler, NOT sent over IPC */
    PageTableEntry *page_table;
    int             page_table_size;

    /* Request file state */
    FILE *request_file;
    int   next_req_time;    /* cpu-tick number when next request fires */
    int   next_req_addr;    /* virtual byte address                    */
    char  next_req_type;    /* 'r' or 'w'                              */
    bool  has_pending_req;
    bool  requests_finished;

    /*
     * cpu_ticks_consumed — total CPU ticks consumed by this process
     * across ALL scheduling slices.  Stored in the PCB so it survives
     * preemption.  Used to match request-file timestamps.
     */
    int   cpu_ticks_consumed;

    /* Page fault / blocking */
    int   io_completion_time; /* wall-clock tick when disk I/O finishes */
    int   faulty_addr;        /* VA that triggered the current fault     */

    /* OS-level PID of the simulated process.out child */
    pid_t pid;
};

/* ================= MESSAGE ================= */
struct msgbuff {
    long           mtype;
    struct Process process;
};

/* ================= SEMAPHORE UNION ================= */
union Semun {
    int val;
    struct semid_ds *buf;
    unsigned short  *array;
};

/* ================= CLOCK SHM ================= */
extern int *shmaddr;
int  getClk(void);
void initClk(void);
void destroyClk(bool terminateAll);

/* ================= SEMAPHORE OPS ================= */
void down(int sem);
void up(int sem);

#endif /* HEADERS_H */