/* libmprobe.c - print libm results as hex floats to compare C libraries bit for bit */
#include <math.h>
#include <stdio.h>

int main(void)
{
    int i;
    for (i = 1; i <= 20000; i++) {
        double x = (double)i * 0.000731 + 0.01;
        volatile double vx = x; /* keep the compiler from folding the calls */
        printf("%a %a %a %a %a %a\n", log(vx), exp(vx), sin(vx), atan2(vx, 1.3), pow(vx, 1.7), sqrt(vx));
    }
    return 0;
}
