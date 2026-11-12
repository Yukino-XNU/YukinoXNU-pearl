"""Generate the independent depth-tested Vulkan rotating tetrahedron workload."""
import json
from pathlib import Path

def generate_geometry(directory,source):
    geometry=json.loads(source.read_text())
    vertices=geometry['vertices'];faces=geometry['faces'];colors=geometry['colors']
    assert len(vertices)==len(faces)==len(colors)==4
    def fl(value):return str(float(value))
    expanded=[vertices[i] for face in faces for i in face]
    vert='''#version 450
layout(push_constant) uniform Transform { mat4 mvp; } transform;
layout(location=0) flat out vec3 face_color;
void main(){
'''
    vert+='const vec3 vertices[12]=vec3[]('+','.join('vec3('+','.join(map(fl,v))+')' for v in expanded)+');\n'
    vert+='const vec3 colors[4]=vec3[]('+','.join('vec3('+','.join(map(fl,v))+')' for v in colors)+');\n'
    vert+='gl_Position=transform.mvp*vec4(vertices[gl_VertexIndex],1);face_color=colors[gl_VertexIndex/3];}\n'
    (directory/'pyramid.vert').write_text(vert)
    (directory/'pyramid.frag').write_text('#version 450\nlayout(location=0) flat in vec3 face_color;\nlayout(location=0) out vec4 color;\nvoid main(){color=vec4(face_color,1);}\n')
    header='/* Generated from pyramid.json. */\n'
    header+='static const float pearl_pyramid_vertices[4][3]={'+','.join('{'+','.join(fl(x)+'f' for x in v)+'}' for v in vertices)+'};\n'
    header+='static const unsigned pearl_pyramid_faces[4][3]={'+','.join('{'+','.join(str(x) for x in f)+'}' for f in faces)+'};\n'
    packed=[0xff000000|int(c[0])*255|int(c[1])*255<<8|int(c[2])*255<<16 for c in colors]
    header+='static const unsigned pearl_pyramid_colors[4]={'+','.join(hex(x)+'U' for x in packed)+'};\n'
    (directory/'pearl-pyramid-geometry.h').write_text(header)

def pyramid_source(original):
    body=original[original.index('int vk_gfx('):].replace('int vk_gfx(','int vk_pyramid(').replace('kVert','kPyramidVert').replace('kFrag','kPyramidFrag').replace('vk-gfx:','vk-3d:')
    def change(old,new):
        nonlocal body
        if body.count(old)!=1:raise ValueError('pyramid source shape changed: '+old[:60])
        body=body.replace(old,new)
    change('   G(wait_fences, vkWaitForFences)','''   G(wait_fences, vkWaitForFences)
   G(reset_cb, vkResetCommandBuffer)
   G(reset_fences, vkResetFences)
   G(cmd_push, vkCmdPushConstants)
   G(destroy_fence, vkDestroyFence)
   G(destroy_cpool, vkDestroyCommandPool)
   G(destroy_pipe, vkDestroyPipeline)
   G(destroy_pl, vkDestroyPipelineLayout)
   G(destroy_shader, vkDestroyShaderModule)
   G(destroy_view, vkDestroyImageView)
   G(destroy_image, vkDestroyImage)
   G(destroy_buffer, vkDestroyBuffer)
   G(unmap_mem, vkUnmapMemory)
   G(free_mem, vkFreeMemory)''')
    change('   V(create_view(dev, &vci, NULL, &view));','''   V(create_view(dev, &vci, NULL, &view));
   VkImageCreateInfo depth_info=ici;depth_info.format=VK_FORMAT_D32_SFLOAT;depth_info.usage=VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   VkImage depth_image;V(create_image(dev,&depth_info,NULL,&depth_image));
   VkMemoryRequirements depth_req;get_img_reqs(dev,depth_image,&depth_req);
   uint32_t depth_type=pick(mem,depth_req.memoryTypeBits,0);if(depth_type==UINT32_MAX)return 1;
   VkMemoryAllocateInfo depth_alloc={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=depth_req.size,.memoryTypeIndex=depth_type};
   VkDeviceMemory depth_memory;V(alloc_mem(dev,&depth_alloc,NULL,&depth_memory));V(bind_img(dev,depth_image,depth_memory,0));
   VkImageViewCreateInfo depth_vci=vci;depth_vci.image=depth_image;depth_vci.format=VK_FORMAT_D32_SFLOAT;depth_vci.subresourceRange.aspectMask=VK_IMAGE_ASPECT_DEPTH_BIT;
   VkImageView depth_view;V(create_view(dev,&depth_vci,NULL,&depth_view));''')
    change('   const VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};','''   const VkPushConstantRange push={.stageFlags=VK_SHADER_STAGE_VERTEX_BIT,.offset=0,.size=64};
   const VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.pushConstantRangeCount=1,.pPushConstantRanges=&push};''')
    change('   const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;','''   const VkPipelineDepthStencilStateCreateInfo depth_state={.sType=VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,.depthTestEnable=VK_TRUE,.depthWriteEnable=VK_TRUE,.depthCompareOp=VK_COMPARE_OP_LESS};
   const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;''')
    change('.pColorAttachmentFormats = &fmt};','.pColorAttachmentFormats = &fmt,.depthAttachmentFormat=VK_FORMAT_D32_SFLOAT};')
    change('.pMultisampleState = &ms, .pColorBlendState = &cb,','.pMultisampleState = &ms,.pDepthStencilState=&depth_state, .pColorBlendState = &cb,')
    change('const VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,','const VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,')
    fence='''   const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   V(create_fence(dev, &fci, NULL, &fence));'''
    change(fence,'')
    change('   const VkCommandBufferBeginInfo cbbi =',fence+'''
   unsigned completed=0,verdict=0;uint64_t checked_total=0;
   uint64_t prepare_total=0,wait_total=0,snapshot_total=0,preview_total=0,validation_total=0,pace_total=0;
   uint32_t *snapshot=malloc((size_t)W*H*sizeof(uint32_t));if(!snapshot)return 1;
   uint64_t started_ns=pearl_frame_now_ns();if(!started_ns)return 1;
   for(unsigned frame=0;;++frame){
   uint64_t frame_started=pearl_frame_now_ns();if(frame_started<started_ns){verdict=1;break;}
   if(frame_started-started_ns>=PEARL_GPU_DURATION_NS)break;
   float matrix[16],points[4][3];pearl_pyramid_matrix(pearl_gpu_rotation_angle(frame_started-started_ns),matrix);pearl_pyramid_aspect(matrix,W,H);pearl_pyramid_project(matrix,points,W,H);
   struct pearl_pyramid_reference reference;pearl_pyramid_prepare_reference(&reference,points);
   if(frame){V(reset_cb(cmd,0));V(reset_fences(dev,1,&fence));}
   for(unsigned i=0;i<W*H;++i)px[i]=0xdeadbeef;
   const VkCommandBufferBeginInfo cbbi =''')
    change('   cmd_barrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &to_color);','''   cmd_barrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &to_color);
   VkImageMemoryBarrier depth_barrier={.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,.dstAccessMask=VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED,.newLayout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.image=depth_image,.subresourceRange={.aspectMask=VK_IMAGE_ASPECT_DEPTH_BIT,.levelCount=1,.layerCount=1}};
   cmd_barrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,0,0,NULL,0,NULL,1,&depth_barrier);''')
    change('{0.0f, 0.0f, 1.0f, 1.0f}','{0.0f, 0.0f, 0.0f, 1.0f}')
    change('   const VkRenderingInfo rinfo =','''   const VkRenderingAttachmentInfo depth_att={.sType=VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,.imageView=depth_view,.imageLayout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,.loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR,.storeOp=VK_ATTACHMENT_STORE_OP_DONT_CARE,.clearValue={.depthStencil={1.0f,0}}};
   const VkRenderingInfo rinfo =''')
    change('.pColorAttachments = &att};','.pColorAttachments = &att,.pDepthAttachment=&depth_att};')
    change('   cmd_draw(cmd, 3, 1, 0, 0);','   cmd_push(cmd,pl,VK_SHADER_STAGE_VERTEX_BIT,0,sizeof(matrix),matrix);\n   cmd_draw(cmd, 12, 1, 0, 0);')
    change('   say("vk-3d: vkQueueSubmit ...");','   uint64_t submitted_ns=pearl_frame_now_ns();prepare_total+=submitted_ns-frame_started;\n   say("vk-3d: vkQueueSubmit ...");')
    body=body[:body.index('   /* RGBA8 bytes')]+'''   uint64_t snapshot_begin=pearl_frame_now_ns();wait_total+=snapshot_begin-submitted_ns;
   memcpy(snapshot,(const void *)px,(size_t)W*H*sizeof(uint32_t));
   uint64_t preview_begin=pearl_frame_now_ns();snapshot_total+=preview_begin-snapshot_begin;
   if(pearl_gpu_present)pearl_gpu_present(snapshot,W,H);
   uint64_t validation_begin=pearl_frame_now_ns();preview_total+=validation_begin-preview_begin;
   unsigned checked=0,bad=0,poison=0,foreground=0;
   struct pearl_pyramid_row reference_row;
   for(unsigned y=0;y<H;++y){
    if(pearl_pyramid_reference_row(&reference,y,W,&reference_row)){say("vk-3d: invalid reference row");++bad;break;}
    for(unsigned x=0;x<W;++x){uint32_t expected=reference_row.colors[x],value=snapshot[y*W+x];if(value==0xdeadbeef)++poison;if(value!=0xff000000U)++foreground;if(!reference_row.valid[x])continue;++checked;if(value!=expected){if(bad<4)say("vk-3d: frame=%u (%u,%u) value=%08x expected=%08x",frame,x,y,value,expected);++bad;}}
   }
   validation_total+=pearl_frame_now_ns()-validation_begin;
   say("vk-3d: frame=%u duration=20s checked=%u wrong=%u poison=%u foreground=%u",frame+1,checked,bad,poison,foreground);
   checked_total+=checked;++completed;
   if(bad||poison||checked<W*H/3||!foreground){verdict=1;break;}
   uint64_t pace_begin=pearl_frame_now_ns(),sleep_ns=pearl_gpu_frame_sleep_ns(started_ns,pace_begin,completed);
   if(sleep_ns)usleep((useconds_t)((sleep_ns+999)/1000));
   pace_total+=pearl_frame_now_ns()-pace_begin;
   }
   double seconds=(pearl_frame_now_ns()-started_ns)/1e9;
   if(completed<2 || seconds<20.0)verdict=1;
   say("vk-3d: frames=%u checked=%llu elapsed=%.3fs throughput=%.2f fps (render+readback+validation+pacing) result=%u",completed,(unsigned long long)checked_total,seconds,seconds>0?completed/seconds:0,verdict);
   if(completed)say("vk-3d: avg-us prepare=%.1f submit-wait-wall=%.1f snapshot-copy=%.1f preview-copy-queue=%.1f validation=%.1f pacing=%.1f",prepare_total/(completed*1000.0),wait_total/(completed*1000.0),snapshot_total/(completed*1000.0),preview_total/(completed*1000.0),validation_total/(completed*1000.0),pace_total/(completed*1000.0));
   free(snapshot);
   destroy_fence(dev,fence,NULL);destroy_cpool(dev,pool,NULL);destroy_pipe(dev,pipe,NULL);destroy_pl(dev,pl,NULL);destroy_shader(dev,vmod,NULL);destroy_shader(dev,fmod,NULL);
   destroy_view(dev,view,NULL);destroy_view(dev,depth_view,NULL);destroy_image(dev,image,NULL);destroy_image(dev,depth_image,NULL);destroy_buffer(dev,buffer,NULL);
   unmap_mem(dev,bmem);free_mem(dev,bmem,NULL);free_mem(dev,imem,NULL);free_mem(dev,depth_memory,NULL);
   return verdict?1:0;
}
'''
    prefix='''
#undef W
#undef H
#define W 1080u
#define H 820u
#include <time.h>
#include <unistd.h>
#include <stdlib.h>
#include "pyramid-math.h"
#include "pyramid-row.h"
#include "frame-timing.h"
static uint64_t pearl_frame_now_ns(void){struct timespec now;if(clock_gettime(CLOCK_MONOTONIC,&now))return 0;return (uint64_t)now.tv_sec*1000000000ULL+(uint64_t)now.tv_nsec;}
static const uint32_t kPyramidVert[]={
#include "vk_pyramid_vert.inc"
};
static const uint32_t kPyramidFrag[]={
#include "vk_pyramid_frag.inc"
};
'''
    return prefix+body
