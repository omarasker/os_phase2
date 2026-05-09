#include "headers.h"

pid_t clkpid, schedulerpid;

key_t msgKey, shmKey;
int msgq_id, shm_id;
int *shmaddrinfo;

struct Process *processes;

#define DEBUG 1
#define DBG(fmt, ...) if (DEBUG) printf(fmt "\n", ##__VA_ARGS__)

/////////////////////// CLEANUP //////////////////////
void clearResources(int signum) {
    DBG("\n[GEN] SIGINT received : cleaning resources");
    kill(clkpid, SIGTERM);
    kill(schedulerpid, SIGTERM);
    msgctl(msgq_id, IPC_RMID, NULL);
    shmctl(shm_id, IPC_RMID, NULL);
    free(processes);
    destroyClk(true);
    DBG("[GEN] Generator exiting");
    exit(0);
}

int main(int argc, char *argv[]) {
    signal(SIGINT, clearResources);

    DBG("\n//////////////// PROCESS GENERATOR START ////////\n");

    /////////////////////// USER INPUT //////////////
    int algorithm = 0;
    int quantum   = 0;
    int nru_k     = 1;

    printf("Choose Scheduling Algorithm:\n");
    printf("1) HPF\n");
    printf("2) RR\n");
    printf("Enter choice: ");
    scanf("%d", &algorithm);

    while (algorithm != 1 && algorithm != 2) {
        printf("Invalid choice. Enter 1 (HPF) or 2 (RR): ");
        scanf("%d", &algorithm);
    }

    if (algorithm == 2) {
        printf("Enter Quantum: ");
        scanf("%d", &quantum);
        printf("Enter K (quantums between R-bit clears): ");
        scanf("%d", &nru_k);
        if (nru_k <= 0) nru_k = 1;
    }

    DBG("[INPUT] Algorithm=%d Quantum=%d K=%d", algorithm, quantum, nru_k);

    //////////////////////MESSAGE QUEUE /////////////////////
    msgKey  = ftok("process_generator.c", 65);
    msgq_id = msgget(msgKey, IPC_CREAT | 0666);
    if (msgq_id == -1) { perror("[MSG] msgget failed"); exit(1); }
    DBG("[MSG] Message queue id=%d", msgq_id);

    ///////////////////// SHARED MEMORY ///////////////////
    shmKey      = ftok("process_generator.c", 66);
    shm_id      = shmget(shmKey, sizeof(int) * 3, IPC_CREAT | 0666);
    if (shm_id == -1) { perror("[SHM] shmget failed"); exit(1); }
    shmaddrinfo = (int *)shmat(shm_id, NULL, 0);
    if (shmaddrinfo == (void *)-1) { perror("[SHM] shmat failed"); exit(1); }

    /////////////////////// FILE INPUT ////////////////////
    const char *filename = "processes.txt";
    if (argc > 1) filename = argv[1];

    DBG("[FILE] Opening: %s", filename);
    FILE *file = fopen(filename, "r");
    if (!file) { perror("[FILE] fopen failed"); exit(1); }

    int N        = 0;
    int capacity = 16;
    int count    = 0;

    processes = malloc(capacity * sizeof(struct Process));
    if (!processes) { perror("malloc"); exit(1); }

    /////////////////////// READ FILE ////////////////////
    char line[256];
    int  lineNum = 0;

    while (fgets(line, sizeof(line), file)) {
        lineNum++;

        /* Skip comments and blank lines */
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '#' || *p == '\0') continue;

        struct Process proc;
        memset(&proc, 0, sizeof(proc));

        /*
         * Format (Phase 2):
         *   id  arrival  runtime  priority  base  limit
         *
         * "base" → DISK_BASE (starting page number on disk)
         * "limit" → MEM_LIMIT (number of virtual pages)
         */
        int parsed = sscanf(p, "%d %d %d %d %d %d",
                            &proc.id,
                            &proc.arrival_time,
                            &proc.running_time,
                            &proc.priority,
                            &proc.DISK_BASE,
                            &proc.MEM_LIMIT);

        if (parsed == 5) {
            /* Only 5 fields: treat 5th as DISK_BASE, MEM_LIMIT defaults to 4 */
            proc.MEM_LIMIT = 4;
            DBG("[FILE] 5-field line — MEM_LIMIT defaulted to 4 for P%d", proc.id);
        } else if (parsed != 6) {
            /* Try old 4-field format (no memory info) */
            parsed = sscanf(p, "%d %d %d %d",
                            &proc.id, &proc.arrival_time,
                            &proc.running_time, &proc.priority);
            if (parsed != 4) {
                fprintf(stderr, "[ERROR] Bad line %d: %s", lineNum, line);
                exit(1);
            }
            proc.DISK_BASE = 0;
            proc.MEM_LIMIT = 4;
            DBG("[FILE] 4-field line — using defaults for P%d", proc.id);
        }

        /* UID = id (used as the process identity inside the MMU) */
        proc.UID = proc.id;

        /* Initialise fields the scheduler will fill in later. */
        proc.remaining_time    = proc.running_time;
        proc.start_time        = -1;
        proc.last_stop_time    = -1;
        proc.finish_time       = -1;
        proc.state             = READY;
        proc.waiting_time      = 0;
        proc.pid               = -1;
        proc.page_table        = NULL;
        proc.page_table_size   = proc.MEM_LIMIT;
        proc.request_file      = NULL;
        proc.has_pending_req   = 0;
        proc.requests_finished = 0;
        proc.io_completion_time= 0;
        proc.faulty_addr       = -1;
        proc.MEMSIZE           = proc.MEM_LIMIT * PAGE_SIZE; /* kept for compatibility */

        DBG("[FILE] P%d  AT=%d BT=%d PR=%d BASE=%d LIMIT=%d",
            proc.id, proc.arrival_time, proc.running_time,
            proc.priority, proc.DISK_BASE, proc.MEM_LIMIT);

        if (count >= capacity) {
            capacity *= 2;
            processes = realloc(processes, capacity * sizeof(struct Process));
            if (!processes) { perror("realloc"); exit(1); }
        }
        processes[count++] = proc;
    }
    fclose(file);

    N = count;
    DBG("[FILE] Total processes = %d", N);

    /////////////////////// START CLOCK /////////////////////
    clkpid = fork();
    if (clkpid == 0) {
        execl("./clk.out", "clk.out", NULL);
        perror("execl clk"); exit(1);
    }
    DBG("[CLK] PID=%d", clkpid);

    /////////////////////// START SCHEDULER /////////////////////
    schedulerpid = fork();
    if (schedulerpid == 0) {
        char algoStr[10], qStr[10], kStr[10];
        sprintf(algoStr, "%d", algorithm);
        sprintf(qStr,    "%d", quantum);
        sprintf(kStr,    "%d", nru_k);
        /* argv: scheduler.out  <algo>  <quantum>  <K> */
        execl("./scheduler.out", "scheduler.out", algoStr, qStr, kStr, NULL);
        perror("execl scheduler"); exit(1);
    }
    DBG("[SCH] PID=%d", schedulerpid);

    //////////////////////// INIT CLOCK ////////////////////////
    initClk();
    DBG("[CLK] Clock initialised");

    /////////////////////// DISPATCH LOOP ////////////////////
    int current = 0;
    while (current < N) {
        int now = getClk();

        if (processes[current].arrival_time <= now) {
            struct msgbuff msg;
            msg.mtype   = 1;
            msg.process = processes[current];

            if (msgsnd(msgq_id, &msg, sizeof(msg.process), 0) == -1) {
                perror("[MSG] msgsnd failed"); exit(1);
            }
            DBG("[MSG] Sent P%d at time %d", msg.process.id, now);
            current++;
        } else {
            int tmp = getClk();
            while (getClk() == tmp) usleep(10000);
        }
    }

    DBG("[GEN] All processes dispatched");

    waitpid(clkpid,       NULL, 0);
    waitpid(schedulerpid, NULL, 0);

    destroyClk(true);
    DBG("[GEN] Done");
    return 0;
}