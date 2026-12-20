// CPU cost per 60 Hz frame (12 textured draws, like smithay does them) with one kind of waste removed at a time
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#define N 12
static double cpu(void){struct timespec t;clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);return t.tv_sec*1e6+t.tv_nsec/1e3;}
static int cmp(const void*a,const void*b){double d=*(double*)a-*(double*)b;return d<0?-1:d>0;}
static GLuint sh(GLenum t,const char*s){GLuint i=glCreateShader(t);glShaderSource(i,1,&s,0);glCompileShader(i);return i;}
int main(void){
 PFNEGLQUERYDEVICESEXTPROC q=(void*)eglGetProcAddress("eglQueryDevicesEXT");PFNEGLGETPLATFORMDISPLAYEXTPROC g=(void*)eglGetProcAddress("eglGetPlatformDisplayEXT");
 PFNEGLCREATEIMAGEKHRPROC ci=(void*)eglGetProcAddress("eglCreateImageKHR");PFNGLEGLIMAGETARGETTEXTURE2DOESPROC it=(void*)eglGetProcAddress("glEGLImageTargetTexture2DOES");
 EGLDeviceEXT d[8];EGLint k;q(8,d,&k);EGLDisplay y=g(EGL_PLATFORM_DEVICE_EXT,d[0],0);eglInitialize(y,0,0);eglBindAPI(EGL_OPENGL_ES_API);
 EGLint at[]={EGL_CONTEXT_CLIENT_VERSION,3,EGL_NONE};EGLContext x=eglCreateContext(y,EGL_NO_CONFIG_KHR,EGL_NO_CONTEXT,at);eglMakeCurrent(y,0,0,x);
 printf("%s\n",glGetString(GL_RENDERER));
 GLuint p=glCreateProgram();glAttachShader(p,sh(GL_VERTEX_SHADER,"attribute vec2 v;attribute vec4 r;uniform mat3 m,t;varying vec2 c;void main(){vec2 q=r.xy+v*r.zw;c=(t*vec3(q,1.)).xy;gl_Position=vec4((m*vec3(q,1.)).xy,0.,1.);}"));
 glAttachShader(p,sh(GL_FRAGMENT_SHADER,"precision mediump float;uniform sampler2D tex;uniform float a;varying vec2 c;void main(){gl_FragColor=texture2D(tex,c)*a;}"));glLinkProgram(p);
 GLint ok;glGetProgramiv(p,GL_LINK_STATUS,&ok);if(!ok){puts("link");return 1;}
 GLint V=glGetAttribLocation(p,"v"),R=glGetAttribLocation(p,"r"),M=glGetUniformLocation(p,"m"),T=glGetUniformLocation(p,"t"),A=glGetUniformLocation(p,"a"),X=glGetUniformLocation(p,"tex");
 GLuint fb,rt,tx[N],im[N],vb;EGLImageKHR ei[N];glGenTextures(1,&rt);glBindTexture(GL_TEXTURE_2D,rt);glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA8,1920,1080);glGenFramebuffers(1,&fb);glBindFramebuffer(GL_FRAMEBUFFER,fb);glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,rt,0);
 glGenTextures(N,tx);glGenTextures(N,im);for(int i=0;i<N;i++){glBindTexture(GL_TEXTURE_2D,tx[i]);glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA8,256,256);ei[i]=ci(y,x,EGL_GL_TEXTURE_2D_KHR,(EGLClientBuffer)(long)tx[i],0);glBindTexture(GL_TEXTURE_2D,im[i]);it(GL_TEXTURE_2D,ei[i]);}
 float qd[]={0,0,1,0,0,1,1,1};glGenBuffers(1,&vb);glBindBuffer(GL_ARRAY_BUFFER,vb);glBufferData(GL_ARRAY_BUFFER,sizeof qd,qd,GL_STATIC_DRAW);
 glViewport(0,0,1920,1080);GLsync s[N]={0};float m[9]={2,0,0,0,2,0,-1,-1,1},r[4]={.1,.1,.1,.1};
 const char*nm[]={"as it is now","without fences","also without repeated state","as now + 4 eglMakeCurrent","as now + 2 EGLImage re-imports"};enum{K=5,F=200};static double z[K][F];
 for(int f=0;f<K*F;f++){int w=f%K;usleep(16000);double b=cpu();
  if(w==3)for(int i=0;i<4;i++)eglMakeCurrent(y,0,0,x);
  if(w==4)for(int i=0;i<2;i++){glBindTexture(GL_TEXTURE_2D,im[i]);it(GL_TEXTURE_2D,ei[i]);glBindTexture(GL_TEXTURE_2D,0);}
  int fen=w!=1&&w!=2,lean=w==2;glBindFramebuffer(GL_FRAMEBUFFER,fb);glEnable(GL_BLEND);glBlendFunc(GL_ONE,GL_ONE_MINUS_SRC_ALPHA);
  for(int i=0;i<N;i++){int st=!lean||i==0;r[0]=.05f*i;
   glBindTexture(GL_TEXTURE_2D,im[i]);
   if(!lean){glActiveTexture(GL_TEXTURE0);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);}
   if(st){glUseProgram(p);glUniform1i(X,0);}
   glUniformMatrix3fv(M,1,0,m);glUniformMatrix3fv(T,1,0,m);glUniform1f(A,1);
   if(st){glEnableVertexAttribArray(V);glBindBuffer(GL_ARRAY_BUFFER,vb);glVertexAttribPointer(V,2,GL_FLOAT,0,0,0);glEnableVertexAttribArray(R);glBindBuffer(GL_ARRAY_BUFFER,0);glVertexAttribDivisor(V,0);glVertexAttribDivisor(R,1);}
   glVertexAttribPointer(R,4,GL_FLOAT,0,0,r);glDrawArraysInstanced(GL_TRIANGLE_STRIP,0,4,1);
   if(!lean){glBindTexture(GL_TEXTURE_2D,0);glDisableVertexAttribArray(V);glDisableVertexAttribArray(R);}
   if(fen){if(s[i]){glWaitSync(s[i],0,GL_TIMEOUT_IGNORED);glDeleteSync(s[i]);}s[i]=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);}
  }
  if(lean){glDisableVertexAttribArray(V);glDisableVertexAttribArray(R);}
  glFlush();z[w][f/K]=cpu()-b;}
 printf("GL error %x\n",glGetError());
 for(int w=0;w<K;w++){qsort(z[w],F,sizeof(double),cmp);printf("%-32s median %6.1f us   p90 %6.1f us\n",nm[w],z[w][F/2],z[w][F*9/10]);}}
