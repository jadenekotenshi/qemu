/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Prints what IRIS GL calls leave in the framebuffer. Run it with both
 * libraries and compare; colours may differ by one:
 *	irisglcmp > host; sgigl irisglcmp > sgi; diff host sgi
 */
#include <stdio.h>
#include <gl/gl.h>
#include <gl/device.h>

static float identity[4][4] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
static float red[] = { AMBIENT, .1, .1, .1, DIFFUSE, .8, .2, .2, SPECULAR, 0, 0, 0, SHININESS, 0, LMNULL };
static float blue[] = { AMBIENT, .1, .1, .1, DIFFUSE, .2, .2, .9, LMNULL };
static float brown[] = { AMBIENT, 0, 0, 0, DIFFUSE, .5, .1, .1, LMNULL };
static float white_light[] = { LCOLOR, 1, 1, 1, POSITION, 0, 0, 1, 0, LMNULL };
static float green_light[] = { LCOLOR, 0, 1, 0, POSITION, 0, 0, 1, 0, LMNULL };
static float one_side[] = { AMBIENT, .3, .3, .3, LMNULL };
static float two_sides[] = { AMBIENT, .3, .3, .3, TWOSIDE, 1, LMNULL };

static void
quad(int back)
{
	static float v[4][3] = { -.5, -.5, 0, .5, -.5, 0, .5, .5, 0, -.5, .5, 0 };
	static float n[3] = { 0, 0, 1 };
	int i;

	bgnpolygon();
	for (i = 0; i < 4; i++) {
		n3f(n);
		v3f(v[back ? 3 - i : i]);
	}
	endpolygon();
}

static unsigned long
middle(void)
{
	unsigned long p;

	lrectread(100, 100, 100, 100, &p);
	return p & 0xffffff;
}

/* lmcolor changes the front material only; which one that is changes with lmbind. */
static void
sides(int test)
{
	switch (test) {
	case 0: lmbind(MATERIAL, 1); break;
	case 1: lmbind(BACKMATERIAL, 2); break;
	case 2: lmbind(MATERIAL, 1); lmcolor(LMC_DIFFUSE); cpack(0x00ff00); break;
	case 3: lmbind(BACKMATERIAL, 0); lmbind(MATERIAL, 1); lmcolor(LMC_DIFFUSE); cpack(0x00ff00);
		lmbind(BACKMATERIAL, 3); break;
	case 4: lmcolor(LMC_DIFFUSE); lmbind(MATERIAL, 2); lmbind(BACKMATERIAL, 3); cpack(0x808000); break;
	case 5: lmbind(BACKMATERIAL, 0); lmbind(MATERIAL, 2); break;
	case 6: lmbind(BACKMATERIAL, 0); lmbind(MATERIAL, 2); lmcolor(LMC_AD); cpack(0x40c0ff); break;
	}
}

static void
define(long nargs, long which)
{
	lmdef(DEFMATERIAL, 7, 0, which ? blue : red);
}

static void
show(char *what, Object o)
{
	cpack(0x102030);
	clear();
	callobj(o);
	printf("%-32s %06lx\n", what, middle());
}

int
main()
{
	int i, back;

	prefposition(100, 299, 100, 299);
	foreground();
	winopen("irisglcmp");
	RGBmode();
	gconfig();
	mmode(MVIEWING);
	ortho2(-1., 1., -1., 1.);
	loadmatrix(identity);
	lmdef(DEFMATERIAL, 1, 0, red);
	lmdef(DEFMATERIAL, 2, 0, blue);
	lmdef(DEFMATERIAL, 3, 0, brown);
	lmdef(DEFLIGHT, 1, 0, white_light);
	lmdef(DEFLMODEL, 1, 0, one_side);
	lmdef(DEFLMODEL, 2, 0, two_sides);
	lmbind(LIGHT0, 1);

	lmbind(LMODEL, 2);
	for (i = 0; i < 7; i++)
		for (back = 0; back < 2; back++) {
			lmcolor(LMC_COLOR);
			cpack(0);
			clear();
			sides(i);
			quad(back);
			printf("material %d %-21s %06lx\n", i, back ? "back" : "front", middle());
		}
	lmcolor(LMC_COLOR);
	lmbind(BACKMATERIAL, 0);

	/* lmbind in an object takes the definition of when it is called. */
	lmbind(LMODEL, 1);
	makeobj(1); callfunc((void *)define, 1, 0); lmbind(MATERIAL, 7); quad(0); closeobj();
	show("defined by a callfunc", 1);
	makeobj(2); lmbind(MATERIAL, 7); quad(0); closeobj();
	show("defined before", 2);
	lmdef(DEFMATERIAL, 7, 0, blue);
	show("changed after makeobj", 2);
	makeobj(3); callfunc((void *)define, 1, 1); lmbind(MATERIAL, 7); quad(0);
	callfunc((void *)define, 1, 0); quad(0); closeobj();
	show("two definitions in one", 3);
	makeobj(4); lmbind(LIGHT0, 2); lmbind(MATERIAL, 7); quad(0); lmbind(LIGHT0, 1); closeobj();
	lmdef(DEFLIGHT, 2, 0, green_light);
	show("a light defined after makeobj", 4);
	makeobj(5); lmbind(MATERIAL, 0); cpack(0x405060); quad(0); lmbind(MATERIAL, 7); closeobj();
	show("no material", 5);
	makeobj(6); callobj(2); cpack(0x00ff00); callobj(5); closeobj();
	show("objects in an object", 6);
	gexit();
	return 0;
}
