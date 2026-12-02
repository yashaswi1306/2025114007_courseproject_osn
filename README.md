# courseproject

for running the code:
make clean all
make -C sample_test clean all (when we were testing with the file given by tas)
cmd+t for seperate terminals for scheduler, client and worker

for scheduler: ./scheduler 8080 PRIORITY formatt ./scheduler tcp_port FIFOPRIORITY [-discovery-port udp_port]

for worker: sudo ./worker -cores 4 -ram 1024 -formatt sudo ./worker [scheduler_ip scheduler_port] -cores num -ram MB [-gpu num] [-discovery-port port]

for client: ./client -user baani formatt ./client [scheduler_ip scheduler_port] [-user username] [-discovery-port port]
to show all connected workers, status, ram, gpus, core free and total: nodes formatt nodes
submitting a job: submit ./sample_test/hello -cores 1 -ram 50 -time 10 -prio 2 format submit prog [args...] -cores c -ram m -time t -prio (1-3) [optional flags]
the optional flags can be: -gpu n to request gpus, -group id to tag the job as part of grp, -depends-on list the dependencies, -preemptible, -every s for a cron job that makes fresh job every s secs, 
to check status: status 1 -format status job_id
getting stdrout and stderr of the job: logs 1 format logs jobid -f(for streaming live)
to cancel a job: cancel 2 format cancel jobid
to migrate the job to diff worker: migrate 2 -format migrate jobid
to list all crons: crons
to stop a crons: cancel-cron tid
to stop job gracefully: drain
to quit client: quit or exit

code break down

2A. Scheduler 

Start the scheduler using:
./scheduler port scheduling_algorithm [-discovery-port port]
The scheduling algorithm can be either FIFO or PRIORITY.
The discovery port is optional and defaults to 9999.
On startup, the scheduler prints its port, selected algorithm, discovery port, and a message indicating that it is ready to accept connections.

2B. Worker 
Start a worker using:
./worker [scheduler_ip scheduler_port] -cores num -ram MB [-gpu num] [-discovery-port port]
The worker first tries to discover the scheduler using UDP broadcast (Section 2C).
If all 3 discovery attempts fail, it falls back to the scheduler IP and port provided through the command line.
If discovery fails and no fallback address is provided, the worker prints an error and exits.
The number of cores is limited to the number of online CPU cores available on the machine.
RAM is also limited to the machine's physical memory. We use sysconf() on Linux and sysctl(HW_MEMSIZE) on macOS to get the available memory.
If the requested cores or RAM exceed the machine's actual resources, the worker clamps the values and prints a warning.
GPU defaults to 0 and is not clamped.
Once registered, every worker gets a unique integer ID from the scheduler, starting from 1001.
Before registration, logs use [WORKER]. After registration, they use [WORKER id].
If the scheduler connection is lost, the worker kills all its running jobs, tries discovery/fallback again, and registers as a new worker with a new ID.

2C. Scheduler Discovery using UDP 

Workers and clients use UDP broadcast to find the scheduler.
They broadcast DISCOVER_SCHEDULER to 255.255.255.255:discovery_port.
A maximum of 3 attempts are made, with each attempt waiting up to 2 seconds using select().
The scheduler listens on a UDP socket configured with SO_REUSEADDR and SO_REUSEPORT.
When it receives a discovery request, it replies with SCHEDULER_TCP_PORT port.
The worker/client gets the scheduler's IP address from the sender address of the UDP reply.


3A. CLI and Login

Start the client using:
./client [scheduler_ip scheduler_port] [-user username] [-discovery-port port]
The client first tries UDP discovery and uses the provided scheduler IP and port only if discovery fails.
If -user is not provided, the client asks for a username.
Usernames must be between 1 and 31 characters and can contain only letters, numbers, _, ., and -.
Invalid usernames are rejected and the client asks again.
The username is sent as the first message to the scheduler.
If the client reconnects, it automatically sends the same username again without asking the user.
Multiple clients are allowed to log in using the same username.
The client also handles asynchronous events from the scheduler. These messages can arrive at any time, even when the client is waiting at the client prompt.
We use select() to monitor both STDIN_FILENO and the scheduler socket so that events can be received without blocking user input.

3B. Commands and Submit Flags 

The client supports the following commands:
nodes: Lists all workers along with their ID, status, free/total cores, RAM, GPU resources, and running job count. 
submit: Submits a job or recurring job template. 
status job_id: Displays the current state of a job, its owner, assigned worker, resource usage, and checkpoint information. 
logs job_id: Displays the stored stdout/stderr output (last 64 KB). 
logs job_id -f: Streams the job's output live until it finishes or the user presses Ctrl+C. 
cancel job_id: Cancels a WAITING, QUEUED, or RUNNING job. 
migrate job_id: Moves a running job away from its current worker. 
crons: Lists all recurring job templates. 
cancel-cron template_id: Stops a recurring job template. 

The submit command supports the following flags:
submit binary -cores num -ram MB -time sec -prio 1-3 [-gpu num] [-depends-on list] [-group id] [-preemptible] [-every sec]
After submitting, the client prints the assigned Job ID or Template ID.

For live logs, pressing Ctrl+C sends SIGINT to stop streaming and returns the user to the client prompt. It does not exit the client.

4A. Concurrency Model 

The scheduler uses a single-threaded event loop based on select().
It monitors the UDP discovery socket, TCP listening socket, worker connections, and client connections.
The event loop has a timeout of 1 second, which also acts as the scheduler's periodic tick.
The job queue has a maximum capacity of 1024 jobs.
If the queue is full, a new submit request immediately returns QUEUE_FULL. The scheduler does not block or silently drop the job.
Jobs internally re-queued by the scheduler (for example, after worker failure, preemption, or migration) are never dropped, even if the queue is already full.
Commands like status and nodes should always be handled without getting blocked by scheduling decisions.

4B. Scheduling Algorithms 

Scheduling is triggered whenever:
A new job is submitted.
A job finishes.
A new worker registers.
A worker heartbeat arrives.
The scheduler's 1-second periodic tick occurs.

FIFO Scheduling:
Jobs are considered in submission order.
The scheduler always tries to schedule the oldest QUEUED job first.
If that job cannot fit on any ALIVE worker, the scheduling pass stops immediately.
This means a smaller job behind it cannot run even if there are enough resources for it (head-of-line blocking).

PRIORITY Scheduling:
Jobs are scheduled according to priority.
Priority 1 is the highest, while priority 3 is the lowest.
Jobs with the same priority are ordered by submission time, with older jobs getting preference.
Aging is also implemented to prevent lower-priority jobs from waiting forever.
Every 10 seconds a job spends in the QUEUED state, its effective priority improves by 1, up to a maximum priority of 1.
Unlike FIFO, if a job cannot fit on any worker, the scheduler skips it and tries the next QUEUED job.

4C. Heartbeats and Fault Tolerance 

Workers send a heartbeat every 2 seconds.
Each heartbeat contains:
CPU load percentage.
Number of currently running jobs.
Telemetry information for each running job.

Worker states depend on the number of missed heartbeats:
0 - ALIVE - Worker can receive new jobs. 
1–2 - SUSPECTED - No new jobs are assigned. 
3 - DEAD - Worker is considered unavailable. 

After 3 seconds of silence, the worker becomes SUSPECTED.
The owner of any job running on that worker receives a warning: WARNING: Worker id SUSPECTED (missed heartbeat).

If a heartbeat arrives again, the worker returns to ALIVE.
After 6 seconds of silence (3 consecutive missed heartbeats), the worker becomes DEAD.
The scheduler notifies affected users: WARNING: Worker id DEAD.

A dropped TCP connection is handled in the same way. The scheduler stops receiving heartbeats and follows the SUSPECTED DEAD transition.

Recovering jobs from dead workers:
Every RUNNING job on a DEAD worker is moved through the following states: RUNNING LOST QUEUED

This happens if the job has fewer than 3 attempts.
If all 3 attempts have been exhausted, the job instead transitions to: RUNNING LOST FAILED_PERMANENT


4D. Load-Aware Scheduling 
Workers calculate their CPU load percentage using: getloadavg(&load,1)/total_cores*100

The result is capped at 100%.

When multiple workers can run a job, the scheduler uses the following tiebreaker order (further refined in Section 13):
1. Prefer idle workers (0 running jobs).
2. Prefer workers that already have the required binary cached.
3. Prefer the worker with the lowest CPU load.
4. If still tied, prefer the worker with fewer running jobs.

The scheduler also logs why a particular worker was selected over other available workers.

5A. Job Isolation and Resource Limits 

Jobs are started using fork() and execvp(). We do not use system().
Each job runs in its own process group using: setpgid(0, 0);

This allows the worker to terminate the entire job and any child processes it creates using: kill(-pid, sig);

Before executing a job, the worker performs the following setup.

1. Working Directory
Creates a separate directory for every job: /tmp/osn_job_JobID/

A checkpoint directory is also created inside it.
The binary is copied into the directory if needed.
If the worker is running as root, the directory and its contents are transferred to the nobody user using chown().
The worker then changes into the job directory using chdir().

2. Dropping Privileges

If the worker is running as root (geteuid()==0):

Looks up the nobody user using getpwnam("nobody").
Calls setgroups(0, NULL).
Calls setgid(pw_gid) before setuid(pw_uid).
Checks all return values and exits with code 126 if any of these operations fail.

If the worker is not running as root, it prints a warning and skips chown(), setgid(), and setuid(). This allows development and testing without sudo.

3. CPU Time Limit

The worker uses setrlimit(RLIMIT_CPU, ...) to limit the CPU time available to the job based on the -time argument.

4. Memory Limit

The memory limit is set using: setrlimit(RLIMIT_AS, ...);

The limit is specified in bytes after converting the requested RAM in MB.

On Linux, the kernel enforces this limit.
On macOS, the worker checks the process RSS using proc_pidinfo() approximately every 200ms and sends SIGKILL if the process exceeds its RAM limit.

5. Additional Safety Limits

To prevent fork bombs and excessively large output files:

RLIMIT_NPROC is set to 64 after dropping privileges.
RLIMIT_FSIZE is set to a limit of around 100 MB.
Inherited file descriptors with fd = 3 are closed.

6. Wall-Clock Timeout

Apart from CPU time, the worker also tracks the actual time elapsed since the job started.

If the job reaches its -time limit in real time, the worker sends SIGKILL and reports: Wall-clock timeout exceeded (times limit)


7. Cleanup

After the job finishes and its final output and status have been sent to the scheduler, the worker recursively removes: /tmp/osn_job_JobID/


5B. Capturing Job Output 

Both stdout and stderr of a job are redirected to: /tmp/osn_job_JobID/output.log

This is done using dup2().
The worker checks the output file approximately every 200ms using O_NONBLOCK.
Any new output is sent to the scheduler while the job is running.
When the job exits, the worker reads and sends any remaining output before sending the final completion or failure message.

5C. Job Cancellation 

Cancellation depends on the current job state.

WAITING or QUEUED jobs are immediately marked as CANCELLED.
For a RUNNING job, the scheduler instructs the worker to send SIGKILL to the job's process group.
The worker waits for the process using waitpid() and frees the cores, RAM, and GPU resources occupied by the job.
The scheduler notifies the job owner: Job id RUNNING CANCELLED (requested by user).

5D. Live Resource Telemetry 

The worker measures resource usage approximately every 200ms.

For every running job, it tracks:
Resident Set Size (RSS) in MB.
Page faults.
CPU time.

The implementation uses:
proc_pidinfo(pid, PROC_PIDTASKINFO, ...) on macOS.
/proc/pid/stat and /proc/pid/statm on Linux.

This information is also included in the worker's 2-second heartbeat.
The worker additionally keeps track of peak RAM usage for jobs that have finished.

5E. Diagnosing Job Failures 
The worker translates waitpid() status and its own kill reasons into readable error messages.

Some examples:
Exit code 127: Exited with code 127 (command not found). 
Other non-zero exit code N: Exited with code N. 
SIGSEGV(11): Terminated by signal 11 (SIGSEGV Segmentation Fault). 
SIGFPE(8): Terminated by signal 8 (SIGFPE Floating Point Exception). 
SIGABRT(6): Terminated by signal 6 (SIGABRT). 
SIGBUS(7/10): Terminated by signal N (SIGBUS). 
SIGILL(4): Terminated by signal 4 (SIGILL). 
SIGKILL(9): Terminated by signal 9 (SIGKILL). 
SIGTERM(15): Terminated by signal 15 (SIGTERM). 

Timeouts and memory failures have their own messages:
Wall-clock timeout exceeded (Ns limit).
Memory limit exceeded (MMB limit).


Section 6: Streaming Logs
The scheduler stores the last 64 KB (65536 bytes) of each job's output in memory.

There are two ways to access logs:

Normal logs: logs job_id
Returns the currently stored output immediately.

Live logs: logs job_id -f
The scheduler first sends the output already stored for the job.
The client then subscribes to live MSG_SCHED_LOG_CHUNK messages.
New output is displayed as it arrives.
When the job finishes, the client prints: -Job id finished --

If the user presses Ctrl+C, the client unsubscribes and returns to the client prompt without exiting.

Section 7: Logging 

Both the scheduler and worker log important events to stdout.

This includes:
State changes.
Scheduling decisions.
Worker registration and disconnection.
Discovery results.
Job execution and completion.

All logging goes through a single log_line() function.

Each log entry includes:
Current local time in [HH:MM:SS] format (24-hour clock).
Either [SCHEDULER] or [WORKER id] as the component identifier.

Section 8: Job Dependencies and Groups 

Jobs can be grouped together and can depend on other jobs or entire groups.

Groups:
The -group id flag assigns a job to a positive integer group ID.

Dependencies:
The -depends-on flag accepts a comma-separated list of job IDs and group references.

Example: -depends-on 1,2,g3
Here,
1 and 2 refer to individual job IDs.
g3 refers to all jobs currently belonging to group 3.

Group references are resolved at submission time. This means only the jobs already present in that group are considered dependencies.
If a job ID is unknown, or a group is empty or does not exist, the submission is rejected with a clear error.

Job States:
If a job has unfinished dependencies, it starts in WAITING.
If all dependencies are already COMPLETED, it directly enters QUEUED.
Once all dependencies become COMPLETED, the job moves from WAITING to QUEUED.

The scheduler sends an event: Job X moved from WAITING to QUEUED (dependency satisfied).

If any dependency ends in FAILED, FAILED_PERMANENT, or CANCELLED, the dependent WAITING job is automatically cancelled.

This cancellation also cascades to any other WAITING jobs that depend on it.

Section 9: Graceful Worker Draining 

Workers can be shut down gracefully without interrupting their currently running jobs.

Draining can be started by:
Typing drain into the worker's stdin.
Pressing Ctrl+C (SIGINT).

Once draining starts:
The worker changes its state to DRAINING.
It sends MSG_WORKER_DRAIN to the scheduler.
The scheduler stops assigning new jobs to it.
The worker continues sending heartbeats while its current jobs finish.
Final job outputs and results are sent to the scheduler as usual.
Heartbeats do not change a DRAINING worker back to ALIVE.

Once all running jobs have finished (active_jobs == 0), the worker prints: Drain complete (0 active jobs). Exiting gracefully.

It then exits without triggering the dead-worker job recovery mechanism.

Section 10: Preemptible Jobs 

Jobs can be marked as preemptible using: -preemptible

Only jobs with priority greater than 1 can be preempted.

Preemption is considered when a priority 1 job cannot be scheduled on any available worker.

How preemption works:
1. The scheduler looks for an ALIVE worker where stopping some running preemptible jobs would free enough cores, RAM, and GPU resources for the priority 1 job.
2. Only RUNNING jobs marked as preemptible and having priority 2 or 3 are considered.
3. If multiple jobs can be stopped, the scheduler chooses them in this order:
   Priority 3 jobs first, followed by priority 2 jobs.
   Within the same priority, more recently submitted jobs are selected first.
4. The scheduler stops only the minimum number of jobs required to make enough resources available.

What happens to preempted jobs:
They move from RUNNING back to QUEUED.
Preemption does not count as a retry attempt.
Their held_for field is set to the ID of the priority 1 job that caused the preemption.
They are skipped during scheduling until that priority 1 job starts, is cancelled, or fails.

Worker Reservation:
Once the required resources are freed, the worker is reserved for the priority 1 job using reserved_for.

This prevents another queued job, including an older job that has aged to priority 1, from taking the newly freed resources before the intended job starts.

Section 11: Fair-Share User Quotas 

The scheduler also implements fair-share scheduling to prevent one user from occupying too many cluster resources.

Before matching a queued job with a worker, the scheduler checks how many cores its owner currently occupies.
A user is considered over quota if they hold strictly more than 50% of the total cores across all non-DEAD workers.

The condition used is: user_running_cores*2  >total_non_dead_cluster_cores

If a user is over quota and another user who is not over quota has at least one QUEUED job, the scheduler skips the first user's job and tries the other user's job.

The scheduler logs this decision only once for each (skipped_job, favored_job) pair, rather than printing the same message on every scheduling tick.

Example: [SCHEDULER] Skipping Job 9 (user mdot, quota exceeded) in favor of Job 11 (user kaush)


Section 12: Recurring (Cron) Jobs 

Recurring jobs can be submitted using the -every flag.

Example: submit binary ... -every sec

This creates a recurring job template instead of a normal single job.
-every cannot be used together with -depends-on.
Template IDs start from 1 and are maintained separately from Job IDs.
The first copy of the job is submitted immediately after registration.
After that, a new QUEUED job is created every specified number of seconds.
A new copy is created even if the previous copy is still running.

The scheduler handles this using cron_tick(), which runs every second.

Whenever a new copy is created, the owner receives an event: [Event] Cron tid injected Job jid (run #n).

Cron commands:
crons
cancel-cron template_id

crons displays all templates along with their ID, interval, number of runs, owner, state, and command.
cancel-cron stops future executions of the selected template.
Jobs that have already been created are not affected.
If the template ID is unknown or already cancelled, the client displays a clear error.

Section 13: Executable Caching 

The system caches executable binaries on workers to avoid transferring the same file repeatedly.

13A. Binary Paths and Identification

If the binary path contains /, the client converts it into an absolute path using realpath() before sending it to the scheduler.
This ensures that paths like ./x refer to the same file regardless of where the scheduler was started.

The following are never transferred or cached:

Bare command names such as ls.
Programs located in standard system directories:
/bin
/sbin
/usr/bin
/usr/sbin
/usr/local/bin
/usr/local/sbin
/opt/homebrew/bin

These programs are executed using execvp() on the worker.

This is also important when workers use different operating systems. For example, a macOS /bin/ls binary cannot simply be executed on a Linux worker.
Missing or unreadable files are not transferred.
All other eligible binaries are identified using SHA-1 based on their contents. The hash is calculated once at submission time.

13B. Cache Storage

Workers store cached binaries in: cache_dir/basename-sha1

The default cache directory is cache.
It can be changed using the OSN_CACHE_DIR environment variable.

The scheduler maintains a record of which SHA-1 hashes are available on each worker using cached[][].

First execution:
When a worker does not have the required binary, the scheduler sends it in chunks.
Example: [SCHEDULER] Job 4: sent ./tests/hello (33560 bytes, sha1 8628...) Worker 1001

Subsequent executions:
If the binary is already cached, the scheduler sends EXEC_CACHED instead of transferring the file again.
Example: [SCHEDULER] Job 5: ./tests/hello already cached (sha1 8628...) on Worker 1001, not sending

13C. Worker Selection Tiebreakers 

When choosing between workers that can run a job, the scheduler follows this order:
1. Idle workers are preferred over workers already running jobs.
2. Among workers in the same group, prefer the one that already has the binary cached.
3. Prefer the worker with the lowest CPU load.
4. If still tied, prefer the worker with fewer running jobs.

13D. LRU Cache and Cache Management

The worker cache has a default maximum size of 512 MB.
This can be changed using: OSN_CACHE_SIZE_MB

Whenever a cached binary is used, its access/modification timestamp is updated using utimes().
When storing a new binary would exceed the cache limit, the worker removes the least recently used files first.
LRU is determined using the oldest modification time (mtime).
The newly stored binary is never evicted during this operation.
Binaries currently being used by RUNNING jobs are also never evicted.
After eviction, the worker sends its updated list of cached hashes to the scheduler.

When a worker starts or reconnects, it scans its cache directory and reports the hashes it already has.

Handling cache misses:

If the scheduler asks for a cached binary that has been deleted from disk:
1. The worker reports CACHE_MISS.
2. The scheduler removes that hash from its record for the worker.
3. The scheduler immediately sends the full binary again.
4. This does not count as a retry attempt.

Section 14: Checkpoints and Live Job Migration 

The system supports checkpoints so that jobs can resume from their saved state when they are migrated or restarted on another worker.

14A. Checkpoint Setup

Every job gets a checkpoint directory: /tmp/osn_job_JobID/checkpoint

If the worker runs as root, this directory is owned by nobody.
The worker sets the OSN_CHECKPOINT_DIR environment variable for the job.
Jobs that support checkpointing can save their current state inside this directory.

To avoid partially written checkpoint files, jobs write to a temporary file first and then rename it atomically: state.tmp state

When the job starts, it checks whether $OSN_CHECKPOINT_DIR/state exists. If it does, the job can load that state and resume from where it left off.

14B. Detecting and Storing Checkpoints

The worker checks the checkpoint file using stat() approximately every 500ms.
Whenever the file changes, the worker reads it and sends MSG_WORKER_CHECKPOINT to the scheduler.
The scheduler stores the latest checkpoint for each job, along with:
Checkpoint number.
Checkpoint size in bytes.
Timestamp.

14C. Restoring Checkpoints

Whenever a job is dispatched again after migration, preemption, or dead-worker recovery, the scheduler checks whether a saved checkpoint exists.
If one is available:
1. The scheduler sends MSG_SCHED_CKPT_DATA to the worker.
2. This happens before sending the binary or EXEC_CACHED and ASSIGN_JOB.
3. The worker writes the checkpoint into $OSN_CHECKPOINT_DIR/state.
4. Only then does it start the job using fork() and execvp().

This allows checkpoint-aware jobs to resume from their previously saved state.

14D. Migrating a Running Job

Migration is triggered using: migrate job_id

The scheduler first checks that:
The job ID exists.
The job is currently in the RUNNING state.

If either condition is not satisfied, it returns a clear error.

Migration process:
1. The scheduler sends MSG_SCHED_STOP_JOB to the worker currently running the job, with the reason STOP_MIGRATE.
2. The worker sends SIGTERM to the job's process group.
3. SIGTERM gives the job an opportunity to save its latest checkpoint before stopping.
4. The worker waits up to 2 seconds for the process to exit.
5. If it is still running after 2 seconds, the worker sends SIGKILL.
6. Once the process exits, the worker checks the checkpoint file one final time.
7. If the checkpoint has changed, it sends the updated checkpoint to the scheduler.
8. The worker then reports that the migration stop is complete.

What happens after migration:
The scheduler moves the job from RUNNING back to QUEUED.
Migration does not count as a retry attempt.
The scheduler sets avoid_worker to the ID of the worker the job was previously running on.
During the next scheduling pass, that worker is excluded if another eligible worker is available.

This helps ensure that the migrated job is actually moved to another worker whenever possible.

14E. Checkpoint Information in Status

The following command: status job_id

also displays information about the latest checkpoint:
Checkpoint number.
Checkpoint size in bytes.
Age of the checkpoint in seconds.
