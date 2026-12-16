/* A very small test helper: CHECK(condition) counts and reports failures. */
#ifndef TEST_H
#define TEST_H
#include <stdio.h>
static int checks, failures;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_NEAR(a, b, tol) do { checks++; double _a = (a), _b = (b); if (!(_a >= _b - (tol) && _a <= _b + (tol))) { failures++; fprintf(stderr, "  FAIL %s:%d: %s = %g, expected %g +- %g\n", __FILE__, __LINE__, #a, _a, _b, (double)(tol)); } } while (0)
#define TEST_DONE(name) do { printf("%-22s %3d checks, %d failed\n", name, checks, failures); return failures ? 1 : 0; } while (0)
#endif
