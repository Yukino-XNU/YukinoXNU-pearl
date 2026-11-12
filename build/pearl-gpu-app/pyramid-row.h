/* SPDX-License-Identifier: MIT */
#pragma once
#include <string.h>
#include "pyramid-math.h"
#define PEARL_PYRAMID_ROW_CAPACITY 1080U
struct pearl_pyramid_row {
 uint32_t colors[PEARL_PYRAMID_ROW_CAPACITY];
 float depth[PEARL_PYRAMID_ROW_CAPACITY];
 uint8_t valid[PEARL_PYRAMID_ROW_CAPACITY];
};
static inline int pearl_pyramid_column_range(double low,double high,unsigned width,int *left,int *right){
 if(!isfinite(low)||!isfinite(high)||low>high||high<0||low>(double)(width-1))return 0;
 *left=low<=0?0:(int)floor(low);
 *right=high>=width-1?(int)width-1:(int)ceil(high);
 return *left<=*right;
}
/* Construct the same exact pixel-center oracle one row at a time. Geometry
 * is evaluated only inside triangle bounds or near projected edge lines.
 * Every image pixel is still compared by the caller. This is never shown
 * as the rendered image; previews continue to use the GPU readback. */
static inline int pearl_pyramid_reference_row(const struct pearl_pyramid_reference *r,
 unsigned y,unsigned width,struct pearl_pyramid_row *row){
 if(!r||!row||!width||width>PEARL_PYRAMID_ROW_CAPACITY)return -1;
 for(unsigned i=0;i<4;++i)for(unsigned c=0;c<3;++c)if(!isfinite(r->points[i][c]))return -1;
 for(unsigned f=0;f<4;++f)if(!isfinite(r->area[f]))return -1;
 for(unsigned e=0;e<12;++e)if(!isfinite(r->edge_length[e]))return -1;
 memset(row->valid,1,width);
 for(unsigned x=0;x<width;++x){row->colors[x]=0xff000000U;row->depth[x]=1.0f;}
 float py=y+0.5f;
 for(unsigned f=0;f<4;++f)for(unsigned e=0;e<3;++e){
  unsigned n=f*3+e;float length=r->edge_length[n],dx=r->edge_dx[n],dy=r->edge_dy[n];
  const float *u=r->points[pearl_pyramid_faces[f][e]];
  if(length<=0)continue;
  if(dy==0){
   if(fabsf(pearl_pyramid_cross(dx,dy,0.5f-u[0],py-u[1]))/length<=1.25f)memset(row->valid,0,width);
   continue;
  }
  int left=0,right=(int)width-1;
  /* Near-horizontal edges use a bounded full-row check to avoid unstable
   * interval division. Other intervals have a2-pixel numerical margin;
   * the original float distance expression makes every final decision. */
  if(fabsf(dy)>=0.001f*length){
   double center=(double)u[0]+(double)dx*((double)py-u[1])/dy-0.5;
   double radius=1.25*(double)length/fabs((double)dy);
   if(!pearl_pyramid_column_range(center-radius-2,center+radius+2,width,&left,&right))continue;
  }
  for(int x=left;x<=right;++x){
   float cross=pearl_pyramid_cross(dx,dy,(float)x+0.5f-u[0],py-u[1]);
   if(fabsf(cross)/length<=1.25f)row->valid[x]=0;
  }
 }
 for(unsigned f=0;f<4;++f){
  if(fabsf(r->area[f])<0.001f||py<r->miny[f]||py>r->maxy[f])continue;
  int left,right;
  if(!pearl_pyramid_column_range((double)r->minx[f]-1,(double)r->maxx[f]+1,width,&left,&right))continue;
  const float *a=r->points[pearl_pyramid_faces[f][0]],*b=r->points[pearl_pyramid_faces[f][1]],*c=r->points[pearl_pyramid_faces[f][2]];
  for(int x=left;x<=right;++x){
   if(!row->valid[x])continue;
   float px=x+0.5f;
   float wa=pearl_pyramid_cross(b[0]-px,b[1]-py,c[0]-px,c[1]-py)/r->area[f];
   float wb=pearl_pyramid_cross(c[0]-px,c[1]-py,a[0]-px,a[1]-py)/r->area[f],wc=1-wa-wb;
   if(wa>=0&&wb>=0&&wc>=0){float z=wa*a[2]+wb*b[2]+wc*c[2];if(z>=0&&z<row->depth[x]){row->depth[x]=z;row->colors[x]=pearl_pyramid_colors[f];}}
  }
 }
 return 0;
}
