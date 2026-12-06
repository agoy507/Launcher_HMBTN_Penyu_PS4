#include "port_base/penyu_host.h"

#include <math.h>

double w2c_host_math1(uint64_t context, int32_t operation, double value)
{
    (void)context;
    switch (operation) {
    case 0:
        return sin(value);
    case 1:
        return cos(value);
    case 2:
        return sqrt(value);
    default:
        return 0.0;
    }
}

double w2c_host_math2(uint64_t context, uint32_t operation, double y, double x)
{
    (void)context;
    (void)operation;
    return atan2(y, x);
}
