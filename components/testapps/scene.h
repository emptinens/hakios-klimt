/*
 * What both test applications draw, so that OpenGL ES and Metal are compared on the same picture: a moving pattern over the
 * whole screen, worked out for every pixel, and a turning cube of six colours before it. The corners are made here, on the
 * processor, each frame; the shaders only pass them on. Clip space, y up; the cube's back faces are left out here, so neither
 * application needs a depth buffer.
 */
#ifndef TESTAPP_SCENE_H
#define TESTAPP_SCENE_H
#include <math.h>

/* at: the corner. color: red, green, blue and 1 for the cube; x, y, the time and 0 for the pattern */
struct scene_vertex { float at[4], color[4]; };
#define SCENE_MOST      (6 + 36)

static unsigned
scene_make(struct scene_vertex *v, double seconds, float width, float height)
{
	static const float faces[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	static const float colors[6][3] = { { 1, .23f, .19f }, { 1, .58f, 0 }, { 1, .8f, 0 }, { .2f, .78f, .35f }, { 0, .48f, 1 }, { .69f, .32f, .87f } };
	static const float corner[6][2] = { { -1, -1 }, { 1, -1 }, { -1, 1 }, { -1, 1 }, { 1, -1 }, { 1, 1 } };
	const float t = (float)fmod(seconds, 1000.0), a = t * 0.9f, b = t * 0.6f, aspect = width / height;
	const float ca = cosf(a), sa = sinf(a), cb = cosf(b), sb = sinf(b);
	unsigned n = 0;

	for (unsigned i = 0; i < 6; i++, n++) {
		v[n] = (struct scene_vertex){ { corner[i][0], corner[i][1], 0.5f, 1 }, { corner[i][0] * aspect, corner[i][1], t, 0 } };
	}
	for (unsigned f = 0; f < 6; f++) {
		const float *o = faces[f], u[3] = { o[1], o[2], o[0] };        /* one edge's direction; the other is their product */
		const float w[3] = { o[1] * u[2] - o[2] * u[1], o[2] * u[0] - o[0] * u[2], o[0] * u[1] - o[1] * u[0] };
		float p[6][3], normal = 0, nx, nz, facing;

		nx = o[0] * ca + o[2] * sa;
		nz = -o[0] * sa + o[2] * ca;
		normal = o[1] * sb + nz * cb;
		for (unsigned i = 0; i < 6; i++) {
			float q[3];

			for (unsigned k = 0; k < 3; k++) {
				q[k] = o[k] + corner[i][0] * u[k] + corner[i][1] * w[k];
			}
			p[i][0] = q[0] * ca + q[2] * sa;
			p[i][2] = -q[0] * sa + q[2] * ca;
			p[i][1] = q[1] * cb - p[i][2] * sb;
			p[i][2] = q[1] * sb + p[i][2] * cb;
		}
		(void)nx;
		/* the eye is at z = 5: a face is seen if its normal points to the eye from the face (which is 1 along the normal) */
		facing = normal * 5.0f - 1.0f;
		if (facing <= 0) {
			continue;
		}
		for (unsigned i = 0; i < 6; i++, n++) {
			const float z = 5.0f - p[i][2], light = 0.55f + 0.45f * normal;

			v[n] = (struct scene_vertex){ { p[i][0] * 1.1f / aspect, p[i][1] * 1.1f, 0.25f * z, z },
				{ colors[f][0] * light, colors[f][1] * light, colors[f][2] * light, 1 } };
		}
	}
	return n;
}
#endif
