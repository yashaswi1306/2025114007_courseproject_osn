# courseproject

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
