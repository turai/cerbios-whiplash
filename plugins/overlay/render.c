// render.c: the small amount of math the cache needs (no C library here).
#include "render.h"

#define PI 3.14159265358979f

float r_sqrt(float x)
{
    if (x <= 0) return 0;
#if defined(__i386__)
    __asm__("fsqrt" : "+t"(x));  // the x87's own: far cheaper than the loop below
    return x;
#endif
    float r = x > 1 ? x : 1;  // Newton from above converges for any x > 0
    for (int i = 0; i < 40; i++) {
        float next = 0.5f * (r + x / r);
        if (next >= r) break;
        r = next;
    }
    return r;
}

float r_sin(float x)
{
    while (x > PI) x -= 2 * PI;
    while (x < -PI) x += 2 * PI;
    if (x > PI / 2) x = PI - x;
    if (x < -PI / 2) x = -PI - x;
    float x2 = x * x;
    return x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72))));
}

float r_cos(float x) { return r_sin(x + PI / 2); }

Mat mat_identity(void)
{
    Mat m = { { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } } };
    return m;
}

Mat mat_mul(const Mat *a, const Mat *b)
{
    Mat r;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) {
            float v = a->m[i][0] * b->m[0][j] + a->m[i][1] * b->m[1][j] + a->m[i][2] * b->m[2][j];
            r.m[i][j] = j == 3 ? v + a->m[i][3] : v;
        }
    }
    return r;
}

Mat mat_rotation(float x, float y, float z, float angle)
{
    float n = r_sqrt(x * x + y * y + z * z);
    if (n == 0) return mat_identity();
    x /= n, y /= n, z /= n;
    float c = r_cos(angle), s = r_sin(angle), t = 1 - c;
    Mat m = { { { t * x * x + c, t * x * y - s * z, t * x * z + s * y, 0 },
                { t * x * y + s * z, t * y * y + c, t * y * z - s * x, 0 },
                { t * x * z - s * y, t * y * z + s * x, t * z * z + c, 0 } } };
    return m;
}

Mat mat_translation(float x, float y, float z)
{
    Mat m = mat_identity();
    m.m[0][3] = x, m.m[1][3] = y, m.m[2][3] = z;
    return m;
}

Mat mat_scale(float x, float y, float z)
{
    Mat m = mat_identity();
    m.m[0][0] = x, m.m[1][1] = y, m.m[2][2] = z;
    return m;
}

void mat_apply(const Mat *m, const float in[3], float out[3])
{
    for (int i = 0; i < 3; i++) out[i] = m->m[i][0] * in[0] + m->m[i][1] * in[1] + m->m[i][2] * in[2] + m->m[i][3];
}
