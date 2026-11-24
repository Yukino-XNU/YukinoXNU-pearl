/* Bounded, opt-in userland wait diagnostics. Never read user memory or print
 * while holding task/thread locks. Samples are advisory, not crash dumps. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern task_t proc_task(proc_t);
extern kern_return_t thread_terminate(thread_t);
extern int hz;
void yukino_sample_start(void);
extern void yukino_sample_task(const char *, int, task_t);

static char names[128];
static int channel;

static bool wanted(const char *name)
{
    size_t size=strlen(name);
    for(const char *p=names;*p;){
        const char *end=strchr(p,',');
        size_t length=end ? (size_t)(end-p):strlen(p);
        if(size && size==length && !strncmp(p,name,size))return true;
        if(!end)break;
        p=end+1;
    }
    return false;
}

static int sample_process(proc_t process, __unused void *context)
{
    char name[32];
    proc_name(proc_pid(process),name,sizeof(name));
    if(!wanted(name))return PROC_RETURNED;
    task_t task=proc_task(process);
    if(!task)return PROC_RETURNED;
    yukino_sample_task(name,proc_pid(process),task);
    return PROC_RETURNED;
}

static void sample_worker(__unused void *context, __unused wait_result_t result)
{
    /* UI diagnostics must also cover an app opened after userland settles.
     * Sampling remains opt-in and stops after at most ten minutes. */
    unsigned rounds=wanted("Preferences")?40:6;
    (void)tsleep(&channel,PZERO,"yukinosample",15*hz);
    for(unsigned i=0;i<rounds;++i){
        printf("SAMPLE round=%u targets=%s\n",i,names);
        proc_iterate(PROC_ALLPROCLIST,sample_process,NULL,NULL,NULL);
        if(i+1<rounds)(void)tsleep(&channel,PZERO,"yukinosample",15*hz);
    }
    thread_terminate(current_thread());
}

void yukino_sample_start(void)
{
    if(!PE_parse_boot_argn("yukino-sample",names,sizeof(names)) || !names[0])return;
    names[sizeof(names)-1]=0;
    if(wanted("Preferences")) {
        const char *ui[]={"backboardd","SpringBoard","PosterBoard","PaperBoard","mediaserverd"};
        for(unsigned i=0;i<sizeof(ui)/sizeof(ui[0]);++i)if(!wanted(ui[i])){
            strlcat(names,",",sizeof(names));strlcat(names,ui[i],sizeof(names));
        }
    }
    thread_t thread;
    if(kernel_thread_start(sample_worker,NULL,&thread)==KERN_SUCCESS)thread_deallocate(thread);
}
