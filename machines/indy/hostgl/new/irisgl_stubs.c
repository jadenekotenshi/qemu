/*
 * The IRIS GL calls that this library does not have: they do nothing, so that
 * a program that wants one starts. Made by iris-guest-tools' irisglshim.py
 * from IRIX 5.3's gl.h, without the calls that irisgl_draw.c has now.
 */
#include "irisgl_shim.h"

long  blkqread(short* a0, short a1)
{
	hgl_irisgl_missing("blkqread");
	return 0;
}

void callfunc(__PFV_ a0, long a1, ...)
{
	hgl_irisgl_missing("callfunc");
}

void  clearhitcode(void)
{
	hgl_irisgl_missing("clearhitcode");
}

void  compactify(long a0)
{
	hgl_irisgl_missing("compactify");
}

void  convolve(long a0, long a1, long a2, long a3, const float* a4, float a5)
{
	hgl_irisgl_missing("convolve");
}

void  curveit(short a0)
{
	hgl_irisgl_missing("curveit");
}

void  dbtext(char* a0)
{
	hgl_irisgl_missing("dbtext");
}

void  deflfont(short a0, short a1, const Lfontchar* a2, long a3, const unsigned short* a4)
{
	hgl_irisgl_missing("deflfont");
}

long  endfeedback(void* a0)
{
	hgl_irisgl_missing("endfeedback");
	return 0;
}

void  endpupmode(void)
{
	hgl_irisgl_missing("endpupmode");
}

void  fbsubtexload(long a0, long a1, long a2, long a3, float a4, float a5, float a6, float a7, unsigned long a8)
{
	hgl_irisgl_missing("fbsubtexload");
}

void  feedback(void* a0, long a1)
{
	hgl_irisgl_missing("feedback");
}

void  gRGBcursor(short* a0, short* a1, short* a2, short* a3, short* a4, short* a5, short* a6, long* a7)
{
	hgl_irisgl_missing("gRGBcursor");
}

void  gethgram(unsigned long* a0)
{
	hgl_irisgl_missing("gethgram");
}

long  gethitcode(void)
{
	hgl_irisgl_missing("gethitcode");
	return 0;
}

void  getminmax(float* a0)
{
	hgl_irisgl_missing("getminmax");
}

void  getscrbox(long* a0, long* a1, long* a2, long* a3)
{
	hgl_irisgl_missing("getscrbox");
}


void  hgram(unsigned long a0, unsigned long a1)
{
	hgl_irisgl_missing("hgram");
}

long  ilbuffer(unsigned long a0)
{
	hgl_irisgl_missing("ilbuffer");
	return 0;
}

void  ildraw(unsigned long a0)
{
	hgl_irisgl_missing("ildraw");
}

long  istexloaded(long a0, long a1)
{
	hgl_irisgl_missing("istexloaded");
	return 0;
}

void  minmax(unsigned long a0, unsigned long a1)
{
	hgl_irisgl_missing("minmax");
}

void  newtag(long a0, long a1, long a2)
{
	hgl_irisgl_missing("newtag");
}

void  passthrough(short a0)
{
	hgl_irisgl_missing("passthrough");
}

void  pixelmap(long a0, long a1, unsigned short* a2)
{
	hgl_irisgl_missing("pixelmap");
}

void  pixeltransfer(long a0, float a1)
{
	hgl_irisgl_missing("pixeltransfer");
}

void  pixmodef(long a0, float a1)
{
	hgl_irisgl_missing("pixmodef");
}

void  pupmode(void)
{
	hgl_irisgl_missing("pupmode");
}

long  qcontrol(long a0, long a1, const short* a2, long a3, short* a4)
{
	hgl_irisgl_missing("qcontrol");
	return 0;
}

void  readcomponent(long a0)
{
	hgl_irisgl_missing("readcomponent");
}

void  scrbox(long a0)
{
	hgl_irisgl_missing("scrbox");
}

void  scrsubdivide(long a0, const float* a1)
{
	hgl_irisgl_missing("scrsubdivide");
}

void  texdef3d(long a0, long a1, long a2, long a3, long a4, const unsigned long* a5, long a6, const float* a7)
{
	hgl_irisgl_missing("texdef3d");
}

void  tlutbind(long a0, long a1)
{
	hgl_irisgl_missing("tlutbind");
}

void  tlutdef(long a0, long a1, long a2, const unsigned long* a3, long a4, const float* a5)
{
	hgl_irisgl_missing("tlutdef");
}


void  xfpt(float a0, float a1, float a2)
{
	hgl_irisgl_missing("xfpt");
}

void  xfpt2(float a0, float a1)
{
	hgl_irisgl_missing("xfpt2");
}

void  xfpt2i(long a0, long a1)
{
	hgl_irisgl_missing("xfpt2i");
}

void  xfpt2s(short a0, short a1)
{
	hgl_irisgl_missing("xfpt2s");
}

void  xfpt4(float a0, float a1, float a2, float a3)
{
	hgl_irisgl_missing("xfpt4");
}

void  xfpt4i(long a0, long a1, long a2, long a3)
{
	hgl_irisgl_missing("xfpt4i");
}

void  xfpt4s(short a0, short a1, short a2, short a3)
{
	hgl_irisgl_missing("xfpt4s");
}

void  xfpti(long a0, long a1, long a2)
{
	hgl_irisgl_missing("xfpti");
}

void  xfpts(short a0, short a1, short a2)
{
	hgl_irisgl_missing("xfpts");
}

void  zdraw(long a0)
{
	hgl_irisgl_missing("zdraw");
}

void  zsource(long a0)
{
	hgl_irisgl_missing("zsource");
}
