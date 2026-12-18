//=============================================================================
// pcie_device.cpp - Device::open: pick the hardware or simulation backend
//=============================================================================
#include "pcie_device.h"

namespace pcie {

std::unique_ptr<Device> openVfioDevice(const std::string &bdf);
std::unique_ptr<Device> openSimDevice();

bool isSimSpec(const std::string &spec) {
  return spec == "sim" || spec == "simulation";
}

std::unique_ptr<Device> Device::open(const std::string &spec) {
  if (isSimSpec(spec))
    return openSimDevice();
  return openVfioDevice(spec);
}

} // namespace pcie
