/**
 * @file tsh.c
 * @brief A tiny shell program with job control
 *
 * This program implements a small Unix shell that parses, interprets,
 * and executes the command line. It supports both foreground and
 * background job execution, job control via signals (SIGCHLD, SIGINT, SIGTSTP), 
 * I/O redirection, and built-in commands (quit, jobs, fg, bg). The shell also keeps
 * a job list to track running and stopped processes. Additionally, it handles 
 * the signals SIGCHLD, SIGINT, SIGTSTP appropriately.
 * 
 * @author Allison Lao alao2@andrew.cmu.edu
 */

#include "csapp.h"
#include "tsh_helper.h"

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * If DEBUG is defined, enable contracts and printing on dbg_printf.
 */
#ifdef DEBUG
/* When debugging is enabled, these form aliases to useful functions */
#define dbg_printf(...) printf(__VA_ARGS__)
#define dbg_requires(...) assert(__VA_ARGS__)
#define dbg_assert(...) assert(__VA_ARGS__)
#define dbg_ensures(...) assert(__VA_ARGS__)
#else
/* When debugging is disabled, no code gets generated for these */
#define dbg_printf(...)
#define dbg_requires(...)
#define dbg_assert(...)
#define dbg_ensures(...)
#endif

//global: ennvironment array
extern char **environ;

/* Function prototypes */
void eval(const char *cmdline);

void sigchld_handler(int sig);
void sigtstp_handler(int sig);
void sigint_handler(int sig);
void sigquit_handler(int sig);
void cleanup(void);

/**
 * @brief The main function for the shell--- it initializes the job list,
 * installs signal handlers, and runs the read/eval loop which repeatedly
 * prints a prompt, reads a command line, and evaluates it by calling eval.
 * Accepts flags -h (help), -v (verbose), and -p (no prompt).
 */
int main(int argc, char **argv) {
    int c;
    char cmdline[MAXLINE_TSH]; // Cmdline for fgets
    bool emit_prompt = true;   // Emit prompt (default)

    // Redirect stderr to stdout (so that driver will get all output
    // on the pipe connected to stdout)
    if (dup2(STDOUT_FILENO, STDERR_FILENO) < 0) {
        perror("dup2 error");
        exit(1);
    }

    // Parse the command line
    while ((c = getopt(argc, argv, "hvp")) != EOF) {
        switch (c) {
        case 'h': // Prints help message
            usage();
            break;
        case 'v': // Emits additional diagnostic info
            verbose = true;
            break;
        case 'p': // Disables prompt printing
            emit_prompt = false;
            break;
        default:
            usage();
        }
    }

    // Create environment variable
    if (putenv(strdup("MY_ENV=42")) < 0) {
        perror("putenv error");
        exit(1);
    }

    // Set buffering mode of stdout to line buffering.
    // This prevents lines from being printed in the wrong order.
    if (setvbuf(stdout, NULL, _IOLBF, 0) < 0) {
        perror("setvbuf error");
        exit(1);
    }

    // Initialize the job list
    init_job_list();

    // Register a function to clean up the job list on program termination.
    // The function may not run in the case of abnormal termination (e.g. when
    // using exit or terminating due to a signal handler), so in those cases,
    // we trust that the OS will clean up any remaining resources.
    if (atexit(cleanup) < 0) {
        perror("atexit error");
        exit(1);
    }

    // Install the signal handlers
    Signal(SIGINT, sigint_handler);   // Handles Ctrl-C
    Signal(SIGTSTP, sigtstp_handler); // Handles Ctrl-Z
    Signal(SIGCHLD, sigchld_handler); // Handles terminated or stopped child

    Signal(SIGTTIN, SIG_IGN);
    Signal(SIGTTOU, SIG_IGN);

    Signal(SIGQUIT, sigquit_handler);

    // Execute the shell's read/eval loop
    while (true) {
        if (emit_prompt) {
            printf("%s", prompt);

            // We must flush stdout since we are not printing a full line.
            fflush(stdout);
        }

        if ((fgets(cmdline, MAXLINE_TSH, stdin) == NULL) && ferror(stdin)) {
            perror("fgets error");
            exit(1);
        }

        if (feof(stdin)) {
            // End of file (Ctrl-D)
            printf("\n");
            return 0;
        }

        // Remove any trailing newline
        char *newline = strchr(cmdline, '\n');
        if (newline != NULL) {
            *newline = '\0';
        }

        // Evaluate the command line
        eval(cmdline);
    }

    return -1; // control never reaches here
}

/**
 * @brief Evaluates a command line entered by the user.
 * This function parses the command line and executes it, and it handles 
 * the built-in commands quit, jobs, fg, bg, and also forks a child 
 * process to execute external additional programs if inputted by the user.
 * Supports foreground and background jobs, I/O redirection, and 
 * uses signal blocking to avoid race conditions.
 *
 * @param cmdline The command line string to evaluate.
 */
void eval(const char *cmdline) {
    parseline_return parse_result;
    struct cmdline_tokens token;
    pid_t pid;
    jid_t jid;
    sigset_t mask, prev;

    // Parse command line
    parse_result = parseline(cmdline, &token);

    if (parse_result == PARSELINE_ERROR || parse_result == PARSELINE_EMPTY) {
        return;
    }

    //quit
    if (token.builtin == BUILTIN_QUIT) exit(0);

    if (token.builtin == BUILTIN_JOBS){
        //race conditions, block signals before forking
        sigemptyset(&mask);
        sigaddset(&mask, SIGCHLD);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTSTP);
        sigprocmask(SIG_BLOCK, &mask, &prev);

        int out = STDOUT_FILENO;
        if (token.outfile != NULL){
            out = open(token.outfile , O_CREAT|O_TRUNC|O_WRONLY, DEF_MODE);
            if (out < 0 ){
                perror(token.outfile);  
                sigprocmask(SIG_SETMASK, &prev, NULL);
                return;
            }
        }
        list_jobs(out);

        //unblock the signals
        sigprocmask(SIG_SETMASK, &prev, NULL);
    }

    if (token.builtin == BUILTIN_NONE) {
        //race conditions, block signals before forking
        sigemptyset(&mask);
        sigaddset(&mask, SIGCHLD);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTSTP);
        sigprocmask(SIG_BLOCK, &mask, &prev);


        if ((pid = fork()) == 0){
            int fileDescriptor;
            //unblock the signals
            sigprocmask(SIG_SETMASK, &prev, NULL);

            if (token.infile != NULL){
                fileDescriptor = open(token.infile , O_RDONLY, DEF_MODE);
                if (fileDescriptor < 0 ){
                    perror(token.infile);  
                    sigprocmask(SIG_SETMASK, &prev, NULL);
                    exit(1);
                }
                dup2(fileDescriptor, STDIN_FILENO);
                close(fileDescriptor);  
            }

            if (token.outfile != NULL){
                fileDescriptor = open(token.outfile , O_CREAT|O_TRUNC|O_WRONLY, DEF_MODE);
                if (fileDescriptor < 0 ){
                    perror(token.outfile);  
                    sigprocmask(SIG_SETMASK, &prev, NULL);
                    exit(1);
                }
                dup2(fileDescriptor, STDOUT_FILENO);
                close(fileDescriptor); 
            }

            setpgid(0,0);
            sigprocmask(SIG_SETMASK, &prev, NULL);

            if (execve(token.argv[0],token.argv, environ) < 0){
                perror(token.argv[0]);
                exit(1);
            }
        }
        //in parent process
        else {
            //foreground
            if (parse_result == PARSELINE_FG){

                sigset_t temp_mask;
                sigemptyset(&temp_mask);

                jid = add_job(pid, FG, cmdline);

                while (fg_job() != 0){
                    sigsuspend(&temp_mask);
                }

                sigprocmask(SIG_SETMASK, &prev, NULL);

            }
            //background
            else{
                jid = add_job(pid, BG, cmdline);
                sigprocmask(SIG_SETMASK, &prev, NULL);
                printf("[%d] (%d) %s\n", jid, pid, cmdline);
            }

        }
    }

    if (token.builtin == BUILTIN_BG || token.builtin == BUILTIN_FG){
        //race conditions, block signals before forking
        sigemptyset(&mask);
        sigaddset(&mask, SIGCHLD);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTSTP);
        sigprocmask(SIG_BLOCK, &mask, &prev);
        sigset_t temp_mask;


         if (token.argc < 2) {
            printf("%s command requires PID or %%jobid argument\n", token.argv[0]);
            sigprocmask(SIG_SETMASK, &prev, NULL);
            return;
        }

        //input is a jid
        if (token.argv[1][0] == '%') {

            jid = atoi(&token.argv[1][1]);
            if (!job_exists(jid)) {
                printf("%s: No such job\n", token.argv[1]);
                sigprocmask(SIG_SETMASK, &prev, NULL);
                return;
            }
            pid = job_get_pid(jid);
        } 
        
        else if (isdigit(token.argv[1][0])) {
            pid = atoi(token.argv[1]);
            jid = job_from_pid(pid);
            if (!job_exists(jid)) {
                printf("(%d): No such process\n", pid);
                sigprocmask(SIG_SETMASK, &prev, NULL);
                return;
            }
        } 

        else {
            printf("%s: argument must be a PID or %%jobid\n", token.argv[0]);
            sigprocmask(SIG_SETMASK, &prev, NULL);
            return;
        }

        //resume process
        kill(-pid, SIGCONT);

        if (token.builtin == BUILTIN_BG) {
            //bg
            job_set_state(jid, BG);
            printf("[%d] (%d) %s\n", jid, pid, job_get_cmdline(jid));
        } 
        
        else {
            //fg
            job_set_state(jid, FG);
            sigemptyset(&temp_mask);

            while (fg_job() != 0) sigsuspend(&temp_mask);
        }

        sigprocmask(SIG_SETMASK, &prev, NULL);
    }

    return;
}

/*****************
 * Signal handlers
 *****************/

/**
 * @brief Handler for SIGCHLD signals.
 * This function reaps all the zombie children that are available 
 * using waitpid with WNOHANG and WUNTRACED. The function also 
 * Updates the job list accordingly, as it deletes jobs that have
 * terminated normally or by signal, and marks jobs as stopped if they
 * received the signal SIGTSTP. Then, it prints a message for jobs that have
 * terminated or stopped by a signal.
 *
 * @param sig The signal number (unused).
 */
void sigchld_handler(int sig) {
    int savedErrno = errno;
    sigset_t mask, prev;
    jid_t jid;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTSTP);
    sigprocmask(SIG_BLOCK, &mask, &prev);

    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED)) > 0){
        jid = job_from_pid(pid);
        if (WIFEXITED(status)){
            delete_job(jid);
        }
        else{
            if (WIFSIGNALED(status)){
                sio_printf("Job [%d] (%d) terminated by signal %d\n", jid, pid, WTERMSIG(status));
                delete_job(jid);
            }

            else if(WIFSTOPPED(status)){
                sio_printf("Job [%d] (%d) stopped by signal %d\n", jid, pid, WSTOPSIG(status));
                job_set_state(jid, ST);

            }
        }
    }

    sigprocmask(SIG_SETMASK, &prev, NULL);
    errno = savedErrno;
}

/**
 * @brief Handler for SIGINT signals (Ctrl-C).
 * This function forwards SIGINT to the entire process group of the current 
 * foreground job, if one exists. If there is no foreground job, then the signal has
 * no effect.
 *
 * @param sig The signal number (unused).
 */
void sigint_handler(int sig) {
    int savedErrno = errno;
    sigset_t mask, prev;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTSTP);
    sigprocmask(SIG_BLOCK, &mask, &prev);
    jid_t jid;


    if ((jid = fg_job()) != 0){
        pid_t pid = job_get_pid(jid);
        kill(-pid, SIGINT);
    }
    
    sigprocmask(SIG_SETMASK, &prev, NULL);
    errno = savedErrno;
}

/**
 * @brief Handler for SIGTSTP signals (Ctrl-Z).
 * This function forwards the signal SIGTSTP to the entire process group of the current 
 * foreground job, if one exists. If there is no foreground job, then the signal has
 * no effect.
 *
 * @param sig The signal number (unused).
 */
void sigtstp_handler(int sig) {
    int savedErrno = errno;
    sigset_t mask, prev;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTSTP);
    sigprocmask(SIG_BLOCK, &mask, &prev);
    jid_t jid;


    if ((jid = fg_job()) != 0){
        pid_t pid = job_get_pid(jid);
        kill(-pid, SIGTSTP);
    }


    sigprocmask(SIG_SETMASK, &prev, NULL);
    errno = savedErrno;

}

/**
 * @brief Attempt to clean up global resources when the program exits.
 *
 * In particular, the job list must be freed at this time, since it may
 * contain leftover buffers from existing or even deleted jobs.
 */
void cleanup(void) {
    // Signals handlers need to be removed before destroying the joblist
    Signal(SIGINT, SIG_DFL);  // Handles Ctrl-C
    Signal(SIGTSTP, SIG_DFL); // Handles Ctrl-Z
    Signal(SIGCHLD, SIG_DFL); // Handles terminated or stopped child

    destroy_job_list();
}
