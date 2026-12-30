#include <unistd.h>
#include <sys/mount.h>
#include <stdio.h>

int main(int argc, char **argv) {
    if (mount("overlay", "/", "overlay", 0,
              "lowerdir=/,upperdir=/jx_upper,workdir=/jx_work") != 0) {
        perror("mount overlay");
        return 1;
    }
    argv[0] = "/bin/bash";
    execv("/bin/bash", argv);
    perror("execv");
    return 1;
}

