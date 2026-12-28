#include "gpu.h"
#include <l4/util/util.h>

int main()
{
  Gpu_driver::Gpu gpu;
  gpu.run();
  l4_sleep_forever();
}
