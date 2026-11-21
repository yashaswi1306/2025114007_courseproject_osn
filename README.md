# courseproject

added job_manager.c in scheduler, it gets the job table, so does teh creating jobs, keeping their output, events, dependencies and cron templates work
scheduler_pass.c does the cheduling pass, orders our queue, picks a worker for each job and preempts and send the jobs
client_handler.c deals with client sessions on the scheduler side, the login, disconnect, submit and routing of each message