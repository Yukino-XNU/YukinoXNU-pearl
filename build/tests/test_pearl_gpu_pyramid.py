"""Validate the 3D reference against independent ray intersections, plus app modes."""
from pathlib import Path
import importlib.util,json,os,subprocess,tempfile,unittest
ROOT=Path(__file__).resolve().parents[2]
class PyramidTests(unittest.TestCase):
 def test_reference_matches_independent_3D_rays_over_rotation(self):
  program=r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "pyramid-math.h"
static void cross(const double a[3],const double b[3],double o[3]){o[0]=a[1]*b[2]-a[2]*b[1];o[1]=a[2]*b[0]-a[0]*b[2];o[2]=a[0]*b[1]-a[1]*b[0];}
static double dot(const double a[3],const double b[3]){return a[0]*b[0]+a[1]*b[1]+a[2]*b[2];}
static uint32_t ray_color(const double vertices[4][3],unsigned x,unsigned y){
 const double origin[3]={0,0,-3.5},ray[3]={((x+0.5)/64.0-1.0)/2.1,-((y+0.5)/64.0-1.0)/2.1,1};double closest=1e9;uint32_t result=0xff000000;
 for(unsigned f=0;f<4;++f){const double *a=vertices[pearl_pyramid_faces[f][0]],*b=vertices[pearl_pyramid_faces[f][1]],*c=vertices[pearl_pyramid_faces[f][2]];double e1[3],e2[3],p[3],t[3],q[3];for(unsigned j=0;j<3;++j){e1[j]=b[j]-a[j];e2[j]=c[j]-a[j];t[j]=origin[j]-a[j];}cross(ray,e2,p);double determinant=dot(e1,p);if(fabs(determinant)<1e-10)continue;double u=dot(t,p)/determinant;if(u<0||u>1)continue;cross(t,e1,q);double v=dot(ray,q)/determinant;if(v<0||u+v>1)continue;double distance=dot(e2,q)/determinant;if(distance>0.1&&distance<10&&distance<closest){closest=distance;result=pearl_pyramid_colors[f];}}
 return result;
}
int main(void){unsigned seen=0;uint64_t previous_hash=0;unsigned changes=0;
 for(unsigned frame=0;frame<90;++frame){float angle=(float)frame*(6.28318530718f/90.0f),matrix[16],projected[4][3];pearl_pyramid_matrix(angle,matrix);pearl_pyramid_project(matrix,projected,128,128);
  double transformed[4][3],cy=cos((double)angle),sy=sin((double)angle),pitch=0.5+sin((double)angle*2.0)*0.22,cx=cos(pitch),sx=sin(pitch);
  for(unsigned i=0;i<4;++i){double x=pearl_pyramid_vertices[i][0],y=pearl_pyramid_vertices[i][1],z=pearl_pyramid_vertices[i][2],ry=cx*y-sx*z,rz=sx*y+cx*z;transformed[i][0]=cy*x+sy*rz;transformed[i][1]=ry;transformed[i][2]=-sy*x+cy*rz;assert(projected[i][0]>=0&&projected[i][0]<128&&projected[i][1]>=0&&projected[i][1]<128&&projected[i][2]>0&&projected[i][2]<1);}
  unsigned checked=0,colored=0;uint64_t hash=1469598103934665603ULL;
  for(unsigned y=0;y<128;++y)for(unsigned x=0;x<128;++x){uint32_t value=0;if(!pearl_pyramid_expected(projected,x,y,&value))continue;assert(value==ray_color(transformed,x,y));++checked;if(value!=0xff000000){++colored;for(unsigned f=0;f<4;++f)if(value==pearl_pyramid_colors[f])seen|=1u<<f;}hash=(hash^value)*1099511628211ULL;}
  assert(checked>128*128/3&&colored>100);if(frame&&hash!=previous_hash)++changes;previous_hash=hash;
 }
 assert(seen==15&&changes>80);puts("PASS:90 perspectives,depth raster reference vs independent3D rays,all4 colored faces,edge exclusion,bounds and changing frames");
}
'''
  with tempfile.TemporaryDirectory() as directory:
   p=Path(directory);(p/'test.c').write_text(program)
   subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I'+str(ROOT/'build/pearl-gpu-app'),'-I'+str(ROOT/'out/pearl/gpu-usertest-src'),str(p/'test.c'),'-lm','-o',str(p/'test')],check=True)
   subprocess.run([str(p/'test')],check=True,timeout=30)
 def test_generated_shader_geometry_and_independent_modes(self):
  spec=importlib.util.spec_from_file_location('pyramid_build',ROOT/'build/pearl-gpu-app/pyramid-build.py');m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
  original=(ROOT/'out/pearl/malimetal-source/usertest/vk_gfx.c').read_text()
  with tempfile.TemporaryDirectory() as directory:
   p=Path(directory);m.generate_geometry(p,ROOT/'build/pearl-gpu-app/pyramid.json')
   for name in ['pyramid.vert','pyramid.frag','pearl-pyramid-geometry.h']:self.assertEqual((p/name).read_bytes(),(ROOT/'out/pearl/gpu-usertest-src'/name).read_bytes())
  generated=(ROOT/'out/pearl/gpu-usertest-src/vk_gfx.c').read_text();self.assertIn(m.pyramid_source(original),generated)
  self.assertIn('.depthTestEnable=VK_TRUE,.depthWriteEnable=VK_TRUE',generated)
  self.assertIn('cmd_draw(cmd, 12, 1, 0, 0)',generated);self.assertIn('PEARL_GPU_DURATION_NS',generated)
  self.assertIn('#define W 1080u',generated);self.assertIn('#define H 820u',generated)
  self.assertIn('seconds<20.0',generated);self.assertIn('pearl_pyramid_reference_row',generated)
  workload=generated[generated.index('int vk_pyramid('):]
  wait=workload.index('VkResult r = wait_fences(')
  success=workload.index('if (r != VK_SUCCESS)',wait)
  snapshot=workload.index('memcpy(snapshot,(const void *)px,',success)
  preview=workload.index('pearl_gpu_present(snapshot,W,H)',snapshot)
  validation=workload.index('value=snapshot[y*W+x]',preview)
  self.assertLess(success,snapshot);self.assertLess(snapshot,preview);self.assertLess(preview,validation)
  self.assertIn('if(bad||poison||checked<W*H/3||!foreground)',generated)
  main=(ROOT/'build/pearl-gpu-app/main.m').read_text();self.assertIn('2D 清屏与三角形',main);self.assertIn('3D 旋转三角锥',main)
  test=(ROOT/'out/pearl/gpu-usertest-src/vk_test.c').read_text()
  self.assertLess(test.index('if(pearl_test_mode==1||pearl_test_mode==2)'),test.index('const VkBufferCreateInfo bci ='))
if __name__=='__main__':unittest.main()
