/* Opt-in task sampling; thread references are collected under the task lock,
 * then registers and bounded user frames are read with no task lock held. */
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/misc_protos.h>
#include <kern/clock.h>
#include <mach/arm/thread_status.h>
#include <vm/vm_map.h>
#include <vm/vm_shared_region.h>

extern kern_return_t thread_get_state(thread_t, int, thread_state_t, mach_msg_type_number_t *);
void yukino_sample_task(const char *, int, task_t);
__attribute__((target("no-neon,no-fp-armv8")))
void yukino_sample_task(const char *name, int pid, task_t task)
{
    task_reference(task);
    thread_t threads[24], thread;
    unsigned count=0;
    task_lock(task);
    queue_iterate(&task->threads,thread,thread_t,task_threads){
        if(count==24)break;
        thread_reference(thread);threads[count++]=thread;
    }
    uint64_t header=task->mach_header_vm_address;
    task_unlock(task);
    uint64_t slide=0;
    vm_shared_region_t region=vm_shared_region_get(task);
    if(region){slide=region->sr_slide;vm_shared_region_deallocate(region);}
    printf("SAMPLE %s[%d] threads=%u slide=0x%llx mh=0x%llx\n",
           name,pid,count,slide,header);
    for(unsigned i=0;i<count;++i){
        arm_thread_state64_t state;
        mach_msg_type_number_t size=ARM_THREAD_STATE64_COUNT;
        kern_return_t result=thread_get_state(threads[i],ARM_THREAD_STATE64,(thread_state_t)&state,&size);
        if(result==KERN_SUCCESS){
            uint64_t fp=state.fp;
            char line[224];int n=0;
            printf("SAMPLE %s t%u pc=0x%llx lr=0x%llx sp=0x%llx\n",
                name,i,(uint64_t)state.pc,(uint64_t)state.lr,(uint64_t)state.sp);
            for(unsigned depth=0;depth<16 && fp && !(fp&15);++depth){
                uint64_t frame[2];
                if(vm_map_read_user(get_task_map(task),fp,frame,sizeof(frame))!=KERN_SUCCESS)break;
                if(!(depth%4))n=snprintf(line,sizeof(line),"SAMPLE %s t%u bt%u",name,i,depth);
                n+=snprintf(line+n,sizeof(line)-n," 0x%llx",frame[1]);
                if(depth%4==3){printf("%s\n",line);n=0;}
                if(frame[0]<=fp || frame[0]-fp>1024*1024)break;
                fp=frame[0];
            }
            if(n)printf("%s\n",line);
        }else printf("SAMPLE %s t%u state unavailable=%d\n",name,i,result);
        if(!strcmp(name,"pearl-varstore")){
            /* Observe the user's saved double bits without using the FPU
             * in the kernel. d8 is the watch uptime and d10 its deadline
             * in the already deployed a4 helper, as its disassembly shows. */
            arm_neon_state64_t neon;
            mach_msg_type_number_t neon_size=ARM_NEON_STATE64_COUNT;
            kern_return_t neon_result=thread_get_state(threads[i],ARM_NEON_STATE64,
                (thread_state_t)&neon,&neon_size);
            if(neon_result==KERN_SUCCESS){
                uint64_t bits[64];
                __builtin_memcpy(bits,&neon,sizeof(bits));
                printf("SAMPLE %s t%u neon d0=%#llx d8=%#llx d9=%#llx d10=%#llx ticks=%llu\n",
                    name,i,(unsigned long long)bits[0],(unsigned long long)bits[16],
                    (unsigned long long)bits[18],(unsigned long long)bits[20],
                    (unsigned long long)mach_absolute_time());
            }else printf("SAMPLE %s t%u neon unavailable=%d\n",name,i,neon_result);
        }
        thread_deallocate(threads[i]);
    }
    task_deallocate(task);
}
