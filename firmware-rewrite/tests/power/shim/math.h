#pragma once
double pow(double, double);
double round(double);
float sinf(float), cosf(float);
#define sqrtf __builtin_sqrtf
#define fabsf __builtin_fabsf
#define fmaxf(a, b) ((a) > (b) ? (a) : (b))
#define isfinite(x) __builtin_isfinite(x)
