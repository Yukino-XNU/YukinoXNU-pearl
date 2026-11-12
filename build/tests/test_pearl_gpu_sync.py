"""GPU-to-host Vulkan dependency and exact versioned GUI file migration."""
from pathlib import Path
import os,subprocess,tempfile,unittest
from test_pearl_native import function
ROOT=Path(__file__).resolve().parents[2]
class SyncTests(unittest.TestCase):
 def test_actual_compute_host_memory_dependency(self):
  source=r'''
#include <assert.h>
#include "compute-sync.h"
static unsigned calls;
static void barrier(VkCommandBuffer command,VkPipelineStageFlags src,VkPipelineStageFlags dst,VkDependencyFlags flags,uint32_t n,const VkMemoryBarrier *memory,uint32_t buffers,const VkBufferMemoryBarrier *b,uint32_t images,const VkImageMemoryBarrier *i){
 assert(command==(VkCommandBuffer)(uintptr_t)(calls?2:1));++calls;
 assert(src==VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT&&dst==VK_PIPELINE_STAGE_HOST_BIT&&!flags&&n==1);
 assert(memory&&memory->sType==VK_STRUCTURE_TYPE_MEMORY_BARRIER&&!memory->pNext);
 assert(memory->srcAccessMask==VK_ACCESS_SHADER_WRITE_BIT&&memory->dstAccessMask==VK_ACCESS_HOST_READ_BIT);
 assert(!buffers&&!b&&!images&&!i);
}
int main(void){pearl_compute_host_read_barrier(barrier,(VkCommandBuffer)(uintptr_t)1);pearl_compute_host_read_barrier(barrier,(VkCommandBuffer)(uintptr_t)2);assert(calls==2);}
'''
  self.run_c(source,['-I'+str(ROOT/'build/pearl-gpu-app'),'-I'+str(ROOT/'out/pearl/mesa-source/include')])
  generated=(ROOT/'out/pearl/gpu-usertest-src/vk_test.c').read_text()
  for command in ['cb','cb2']:
   start=generated.index('cmd_dispatch('+command+', COUNT / 64, 1, 1);')
   depend=generated.index('pearl_compute_host_read_barrier(cmd_host_barrier, '+command+');',start)
   end=generated.index('VK(end_cb('+command+'));',start)
   self.assertLess(start,depend);self.assertLess(depend,end)
  self.assertIn('const uint32_t want_value = i * i + 7u;',generated)
  self.assertIn('if (bad) {\n      destroy_device(dev, NULL);\n      return 1;',generated)

 def run_c(self,source,includes=()):
  with tempfile.TemporaryDirectory() as directory:
   p=Path(directory);(p/'test.c').write_text(source)
   subprocess.run([os.environ.get('HOST_CC','cc'),'-std=gnu11','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',*includes,str(p/'test.c'),'-o',str(p/'test')],check=True)
   subprocess.run([str(p/'test')],cwd=p,check=True,timeout=30)

 def test_atomic_GUI_upgrade_and_failures(self):
  source=(ROOT/'build/pearl-gpu-app/install.m').read_text()
  body=function(source,'static int app_file(').replace('st.st_uid==0','st.st_uid==getuid()')
  upgrade=function(source,'static int app_executable(')
  program=r'''
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include <assert.h>
static int fail_rename;static unsigned revision=1;
static int rename_model(const char *a,const char *b){if(fail_rename){errno=EIO;return -1;}return rename(a,b);}
#define rename rename_model
BODY
UPGRADE
#undef rename
static const unsigned char old[]={1,2,3,4},fresh[]={5,6,7,8,9};
static void init(const char *directory){assert(!mkdir(directory,0755));char path[256];snprintf(path,sizeof(path),"%s/gpu-test",directory);assert(!app_file(path,old,sizeof(old),0755));}
static int update(const char *directory){return app_executable(directory,fresh,sizeof(fresh),old,sizeof(old),revision);}
int main(void){
 init("success");assert(!update("success")&&!update("success"));assert(!app_file("success/gpu-test.pearl-original",old,sizeof(old),0755));
 assert(!app_file("success/gpu-test",fresh,sizeof(fresh),0755));
 assert(!mkdir("new",0755)&&!update("new"));assert(access("new/gpu-test.pearl-original",F_OK)<0);
 init("unknown");int fd=open("unknown/gpu-test",O_WRONLY|O_TRUNC);assert(fd>=0&&write(fd,fresh,sizeof(fresh)-1)==sizeof(fresh)-1);close(fd);assert(update("unknown")<0&&access("unknown/gpu-test.pearl-original",F_OK)<0);
 init("link");assert(!unlink("link/gpu-test")&&!symlink("../success/gpu-test","link/gpu-test"));assert(update("link")<0);
 init("backup");assert(!app_file("backup/gpu-test.pearl-original",fresh,sizeof(fresh),0755));assert(update("backup")<0&&!app_file("backup/gpu-test",old,sizeof(old),0755));
 init("stage");assert(!app_file("stage/gpu-test.pearl-sync-stage",old,sizeof(old),0755));assert(update("stage")<0&&!app_file("stage/gpu-test",old,sizeof(old),0755));
 init("mode");assert(!chmod("mode/gpu-test",04755)&&update("mode")<0);
 init("rename");fail_rename=1;assert(update("rename")<0&&!app_file("rename/gpu-test",old,sizeof(old),0755));fail_rename=0;assert(!update("rename"));
 return 0;
}
'''.replace('BODY',body).replace('UPGRADE',upgrade)
  self.run_c(program)
  newer=program.replace('static unsigned revision=1','static unsigned revision=2').replace('gpu-test.pearl-original','gpu-test.pearl-sync-v2-original').replace('gpu-test.pearl-sync-stage','gpu-test.pearl-graphics-stage')
  self.run_c(newer)
  large=program.replace('static unsigned revision=1','static unsigned revision=3').replace('gpu-test.pearl-original','gpu-test.pearl-graphics-v3-original').replace('gpu-test.pearl-sync-stage','gpu-test.pearl-large-stage')
  self.run_c(large)
  row=program.replace('static unsigned revision=1','static unsigned revision=4').replace('gpu-test.pearl-original','gpu-test.pearl-large-v4-original').replace('gpu-test.pearl-sync-stage','gpu-test.pearl-row-stage')
  self.run_c(row)
  pool=program.replace('static unsigned revision=1','static unsigned revision=5').replace('gpu-test.pearl-original','gpu-test.pearl-row-v5-original').replace('gpu-test.pearl-sync-stage','gpu-test.pearl-pool-stage')
  self.run_c(pool)
  metal=program.replace('static unsigned revision=1','static unsigned revision=6').replace('gpu-test.pearl-original','gpu-test.pearl-pool-v6-original').replace('gpu-test.pearl-sync-stage','gpu-test.pearl-metal-stage')
  self.run_c(metal)
if __name__=='__main__':unittest.main()
