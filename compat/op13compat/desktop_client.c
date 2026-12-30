#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include "dsu_service_scope.h"

int main(int argc,char **argv)
{
    if(argc<4 || !dsu_runtime() || (strcmp(argv[2],"bm") && strcmp(argv[2],"aa")))return 2;
    char path[128];snprintf(path,sizeof(path),"/proc/%d/ns/mnt",atoi(argv[1]));
    int fd=open(path,O_RDONLY|O_CLOEXEC);
    if(fd<0 || setns(fd,CLONE_NEWNS))return 2;
    close(fd);
    pid_t pid=fork();if(pid<0)return 2;
    if(!pid) {
        if(prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()==1)_exit(2);
        raise(SIGSTOP);
        setenv("LD_LIBRARY_PATH","/system/lib64/chipset-sdk-sp:/system/lib64/chipset-sdk:/system/lib64/chipset-pub-sdk:/system/lib64:/vendor/lib64:/system/lib64/platformsdk",1);
        const char *bridge=getenv("HMOS7_TOKEN_LIBRARY");
        if(!bridge)bridge="/system/lib64/libsamgr_desktop_bridge.so";
        const char *compat=getenv("HMOS7_CLIENT_COMPAT");
        if(!compat)compat="/system/lib64/libop13compat.so";
        char preload[1024];
        snprintf(preload,sizeof(preload),"%s%s%s",bridge,
                 compat && *compat ? ":" : "",compat && *compat ? compat : "");
        setenv("LD_PRELOAD",preload,1);
        snprintf(path,sizeof(path),"/system/bin/%s",argv[2]);
        argv[2]=path;execv(path,argv+2);_exit(127);
    }
    int status;
    if(waitpid(pid,&status,WUNTRACED)!=pid || !WIFSTOPPED(status) || !dsu_register_child(pid,argv[2])) {
        kill(pid,SIGKILL);waitpid(pid,&status,0);return 2;
    }
    kill(pid,SIGCONT);
    waitpid(pid,&status,0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128+WTERMSIG(status);
}
