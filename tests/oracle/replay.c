#define _POSIX_C_SOURCE 200809L
#include "oracle.h"
#include <errno.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
bool oracle_replay(const char *qemu, const char *runner, const oracle_image *image, observation *out) {
    FILE *input = tmpfile(), *output = tmpfile();
    bool ok = false;
    if (!input || !output || fwrite(image, sizeof(*image), 1, input) != 1 || fseek(input, 0, SEEK_SET))
        goto done;
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions))
        goto done;
    pid_t child;
    char *args[] = {(char *)qemu, "-cpu", "max,sve=on,sve128=on,sve256=off,sme=off", (char *)runner, nullptr};
    int error = posix_spawn_file_actions_adddup2(&actions, fileno(input), STDIN_FILENO);
    if (!error)
        error = posix_spawn_file_actions_adddup2(&actions, fileno(output), STDOUT_FILENO);
    if (!error)
        error = posix_spawnp(&child, qemu, &actions, nullptr, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error)
        goto done;
    int status;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (waited == child)
            fprintf(stderr, "guest runner wait status %d\n", status);
        goto done;
    }
    ok = fseek(output, 0, SEEK_SET) == 0 && fread(out, sizeof(*out), 1, output) == 1 &&
         fgetc(output) == EOF;
done:
    if (input)
        fclose(input);
    if (output)
        fclose(output);
    return ok;
}
