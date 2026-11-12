/* SPDX-License-Identifier: MIT */
#pragma once
#include <math.h>
#include <stdint.h>
#include "pearl-pyramid-geometry.h"
static inline void pearl_pyramid_matrix(float angle,float matrix[16]){
 float cy=cosf(angle),sy=sinf(angle),pitch=0.5f+sinf(angle*2.0f)*0.22f,cx=cosf(pitch),sx=sinf(pitch);
 const float scale=2.1f,a=10.0f/9.9f,b=-1.0f/9.9f;
 const float rows[4][4]={{scale*cy,scale*sy*sx,scale*sy*cx,0},{0,-scale*cx,scale*sx,0},{-a*sy,a*cy*sx,a*cy*cx,a*3.5f+b},{-sy,cy*sx,cy*cx,3.5f}};
 for(unsigned c=0;c<4;++c)for(unsigned r=0;r<4;++r)matrix[c*4+r]=rows[r][c];
}
static inline void pearl_pyramid_project(const float m[16],float points[4][3],unsigned width,unsigned height){
 for(unsigned i=0;i<4;++i){float clip[4]={0};for(unsigned r=0;r<4;++r){clip[r]=m[12+r];for(unsigned c=0;c<3;++c)clip[r]+=m[c*4+r]*pearl_pyramid_vertices[i][c];}
  points[i][0]=(clip[0]/clip[3]+1.0f)*0.5f*width;points[i][1]=(clip[1]/clip[3]+1.0f)*0.5f*height;points[i][2]=clip[2]/clip[3];}
}
static inline void pearl_pyramid_aspect(float matrix[16],unsigned width,unsigned height){
 float inverse_aspect=(float)height/(float)width;
 for(unsigned c=0;c<4;++c)matrix[c*4]*=inverse_aspect;
}
static inline float pearl_pyramid_cross(float ax,float ay,float bx,float by){return ax*by-ay*bx;}
/* Pixel-center reference, depth LESS, no culling. Exclude <=1.25 pixels from
 * projected edges to avoid implementation-dependent edge/subpixel rules. */
static inline int pearl_pyramid_expected(const float p[4][3],unsigned x,unsigned y,uint32_t *color){
 float px=x+0.5f,py=y+0.5f,depth=1.0f;uint32_t expected=0xff000000U;
 for(unsigned f=0;f<4;++f){const float *a=p[pearl_pyramid_faces[f][0]],*b=p[pearl_pyramid_faces[f][1]],*c=p[pearl_pyramid_faces[f][2]];
  const float *v[3]={a,b,c};for(unsigned e=0;e<3;++e){const float *u=v[e],*w=v[(e+1)%3];float dx=w[0]-u[0],dy=w[1]-u[1],length=hypotf(dx,dy);if(length>0&&fabsf(pearl_pyramid_cross(dx,dy,px-u[0],py-u[1]))/length<=1.25f)return 0;}
  float area=pearl_pyramid_cross(b[0]-a[0],b[1]-a[1],c[0]-a[0],c[1]-a[1]);if(fabsf(area)<0.001f)continue;
  float wa=pearl_pyramid_cross(b[0]-px,b[1]-py,c[0]-px,c[1]-py)/area;
  float wb=pearl_pyramid_cross(c[0]-px,c[1]-py,a[0]-px,a[1]-py)/area,wc=1-wa-wb;
  if(wa>=0&&wb>=0&&wc>=0){float z=wa*a[2]+wb*b[2]+wc*c[2];if(z>=0&&z<depth){depth=z;expected=pearl_pyramid_colors[f];}}
 }
 *color=expected;return 1;
}
struct pearl_pyramid_reference {
 float points[4][3],area[4],edge_dx[12],edge_dy[12],edge_length[12];
 float minx[4],maxx[4],miny[4],maxy[4];
};
static inline void pearl_pyramid_prepare_reference(struct pearl_pyramid_reference *r,const float p[4][3]){
 for(unsigned i=0;i<4;++i)for(unsigned j=0;j<3;++j)r->points[i][j]=p[i][j];
 for(unsigned f=0;f<4;++f){const float *a=p[pearl_pyramid_faces[f][0]],*b=p[pearl_pyramid_faces[f][1]],*c=p[pearl_pyramid_faces[f][2]];
  r->area[f]=pearl_pyramid_cross(b[0]-a[0],b[1]-a[1],c[0]-a[0],c[1]-a[1]);
  r->minx[f]=fminf(a[0],fminf(b[0],c[0]));r->maxx[f]=fmaxf(a[0],fmaxf(b[0],c[0]));
  r->miny[f]=fminf(a[1],fminf(b[1],c[1]));r->maxy[f]=fmaxf(a[1],fmaxf(b[1],c[1]));
  const float *v[3]={a,b,c};for(unsigned e=0;e<3;++e){unsigned n=f*3+e;r->edge_dx[n]=v[(e+1)%3][0]-v[e][0];r->edge_dy[n]=v[(e+1)%3][1]-v[e][1];r->edge_length[n]=hypotf(r->edge_dx[n],r->edge_dy[n]);}
 }
}
/* Same oracle as above. Geometry is prepared once per frame. Near an edge,
 * use the original oracle verbatim to preserve its exact exclusion rules. */
static inline int pearl_pyramid_expected_prepared(const struct pearl_pyramid_reference *r,unsigned x,unsigned y,uint32_t *color){
 float px=x+0.5f,py=y+0.5f;
 for(unsigned f=0;f<4;++f)for(unsigned e=0;e<3;++e){unsigned n=f*3+e;const float *u=r->points[pearl_pyramid_faces[f][e]];
  float cross=pearl_pyramid_cross(r->edge_dx[n],r->edge_dy[n],px-u[0],py-u[1]);
  if(r->edge_length[n]>0 && fabsf(cross)<=1.26f*r->edge_length[n])return pearl_pyramid_expected(r->points,x,y,color);
 }
 float depth=1.0f;uint32_t expected=0xff000000U;
 for(unsigned f=0;f<4;++f){
  if(px<r->minx[f]||px>r->maxx[f]||py<r->miny[f]||py>r->maxy[f]||fabsf(r->area[f])<0.001f)continue;
  const float *a=r->points[pearl_pyramid_faces[f][0]],*b=r->points[pearl_pyramid_faces[f][1]],*c=r->points[pearl_pyramid_faces[f][2]];
  float wa=pearl_pyramid_cross(b[0]-px,b[1]-py,c[0]-px,c[1]-py)/r->area[f];
  float wb=pearl_pyramid_cross(c[0]-px,c[1]-py,a[0]-px,a[1]-py)/r->area[f],wc=1-wa-wb;
  if(wa>=0&&wb>=0&&wc>=0){float z=wa*a[2]+wb*b[2]+wc*c[2];if(z>=0&&z<depth){depth=z;expected=pearl_pyramid_colors[f];}}
 }
 *color=expected;return 1;
}
