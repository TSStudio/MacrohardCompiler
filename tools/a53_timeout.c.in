#ifdef MACROHARD_A53_TIMEOUT_STANDALONE

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t timed_out;
static pid_t child_pid = -1;

static void handle_alarm(int signal_number) {
  (void)signal_number;
  timed_out = 1;
  if (child_pid > 0) kill(child_pid, SIGKILL);
}

int main(int argc, char** argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: a53_timeout SECONDS PROGRAM [ARG ...]\n");
    return 2;
  }
  char* end = NULL;
  long seconds = strtol(argv[1], &end, 10);
  if (!end || *end != '\0' || seconds <= 0) {
    fprintf(stderr, "invalid timeout: %s\n", argv[1]);
    return 2;
  }

  child_pid = fork();
  if (child_pid < 0) {
    perror("fork");
    return 2;
  }
  if (child_pid == 0) {
    execvp(argv[2], &argv[2]);
    perror("execvp");
    _exit(127);
  }

  signal(SIGALRM, handle_alarm);
  alarm((unsigned int)seconds);
  int status = 0;
  while (waitpid(child_pid, &status, 0) < 0) {
    if (timed_out) break;
  }
  alarm(0);
  if (timed_out) {
    waitpid(child_pid, &status, 0);
    return 124;
  }
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return 2;
}

#endif
