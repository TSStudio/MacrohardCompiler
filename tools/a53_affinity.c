#define _GNU_SOURCE

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int add_cpu_range(cpu_set_t* set, const char* begin, const char* end) {
    char* parsed_end = NULL;
    errno = 0;
    long first = strtol(begin, &parsed_end, 10);
    if (errno != 0 || parsed_end == begin || first < 0 || first >= CPU_SETSIZE) return -1;

    long last = first;
    if (parsed_end < end && *parsed_end == '-') {
        const char* range_end = parsed_end + 1;
        errno = 0;
        last = strtol(range_end, &parsed_end, 10);
        if (errno != 0 || parsed_end == range_end || last < first ||
            last >= CPU_SETSIZE) {
            return -1;
        }
    }
    if (parsed_end != end) return -1;
    for (long cpu = first; cpu <= last; ++cpu) CPU_SET((int)cpu, set);
    return 0;
}

static int parse_cpu_list(const char* text, cpu_set_t* set) {
    CPU_ZERO(set);
    if (!text || *text == '\0') return -1;
    const char* item = text;
    while (*item != '\0') {
        const char* end = strchr(item, ',');
        if (!end) end = item + strlen(item);
        if (add_cpu_range(set, item, end) != 0) return -1;
        item = *end == ',' ? end + 1 : end;
    }
    return CPU_COUNT(set) == 0 ? -1 : 0;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s CPU-LIST PROGRAM [ARG ...]\n", argv[0]);
        return 2;
    }

    cpu_set_t set;
    if (parse_cpu_list(argv[1], &set) != 0) {
        fprintf(stderr, "invalid CPU list: %s\n", argv[1]);
        return 2;
    }
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        fprintf(stderr, "sched_setaffinity(%s): %s\n", argv[1], strerror(errno));
        return 126;
    }
    execvp(argv[2], &argv[2]);
    fprintf(stderr, "execvp(%s): %s\n", argv[2], strerror(errno));
    return 127;
}
