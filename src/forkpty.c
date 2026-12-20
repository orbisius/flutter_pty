#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>

pid_t pty_forkpty(
    int *master,
    int *slave,
    const struct termios *termp,
    const struct winsize *winp)
{
    // Both ends are close-on-exec FROM THE OPEN: a fork in between, such as a git
    // the app starts, and every later pane's shell would otherwise inherit this
    // terminal, keep it alive after its pane ended, and be able to read what is
    // typed into it. The child's copies on 0, 1 and 2 come from dup2, which does not
    // copy the flag, so the child keeps those through its exec.
    int ptm = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC);

    if (ptm < 0)
    {
        return -1;
    }

    if (grantpt(ptm) || unlockpt(ptm))
    {
        close(ptm);

        return -1;
    }

    char *devname;

    if ((devname = ptsname(ptm)) == NULL)
    {
        close(ptm);

        return -1;
    }

    int pts = open(devname, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (pts < 0)
    {
        close(ptm);

        return -1;
    }

    if (termp)
    {
        tcsetattr(pts, TCSAFLUSH, termp);
    }

    if (winp)
    {
        ioctl(pts, TIOCSWINSZ, winp);
    }

    pid_t pid = fork();

    if (pid < 0)
    {
        close(pts);
        close(ptm);

        return -1;
    }

    if (pid == 0)
    {
        setsid();
        if (ioctl(pts, TIOCSCTTY, (char *)NULL) == -1)
            exit(-1);

        dup2(pts, STDIN_FILENO);
        dup2(pts, STDOUT_FILENO);
        dup2(pts, STDERR_FILENO);

        if (pts > 2)
        {
            close(pts);
        }
        else
        {
            // An app started without a stdin or stdout gets this end on 0, 1 or 2,
            // where the dup2 onto itself keeps the close-on-exec flag: the exec
            // would take the child's terminal away.
            fcntl(pts, F_SETFD, 0);
        }
    }
    else
    {
        *master = ptm;

        // The child has its own copies. Kept open here, this end would never let
        // the master see the child go: the reader would wait forever, and the
        // file would stay open until the app quits.
        if (slave)
        {
            *slave = pts;
        }
        else
        {
            close(pts);
        }
    }

    return pid;
}
