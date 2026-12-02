# courseproject

for running the code:
make clean all
make -C sample_test clean all (when we were testing with the file given by tas)
cmd+t for seperate terminals for scheduler, client and worker

for scheduler: ./scheduler 8080 PRIORITY - formatt ./scheduler tcp_port FIFO|PRIORITY [-discovery-port udp_port]

for worker: sudo ./worker -cores 4 -ram 1024 -formatt sudo ./worker [scheduler_ip scheduler_port] -cores num -ram MB [-gpu num] [-discovery-port port]

for client: ./client -user baani - formatt ./client [scheduler_ip scheduler_port] [-user username] [-discovery-port port]
to show all connected workers, status, ram, gpus, core free and total: nodes - formatt nodes
submitting a job: submit ./sample_test/hello -cores 1 -ram 50 -time 10 -prio 2 - format submit prog [args...] -cores c -ram m -time t -prio (1-3) [optional flags]
the optional flags can be: -gpu n to request gpus, -group id to tag the job as part of grp, -depends-on list the dependencies, -preemptible, -every s for a cron job that makes fresh job every s secs, 
to check status: status 1 -format status job_id
getting stdrout and stderr of the job: logs 1 - format logs jobid -f(for streaming live)
to cancel a job: cancel 2 - format cancel jobid
to migrate the job to diff worker: migrate 2 -format migrate jobid
to list all crons: crons
to stop a crons: cancel-cron tid
to stop job gracefully: drain
to quit client: quit or exit

added job_manager.c in scheduler, it gets the job table, so does teh creating jobs, keeping their output, events, dependencies and cron templates work
scheduler_pass.c does the cheduling pass, orders our queue, picks a worker for each job and preempts and send the jobs
client_handler.c deals with client sessions on the scheduler side, the login, disconnect, submit and routing of each message
added client_queries.c. It handles the client commands that look at or change things: nodes, status, logs, cancel, migrate, crons

added the struct containing info for client in client.h
commands.c basically turns what the user is typinf into msgs for the scheduler
wrote main.c for client. definesthe entry point for the client; the logina nd the prompt that shows the Event lines as they arrive 

added tests:
counter_ckpt.c counts to 20 and saves a checkpoint a each step for mugration to resume
added cpu_burner.c it's a test job that spins forever so the time limit has to kill it
exit_code3.c has test job that exits with code 3 so we should see "Exited with code 3."
