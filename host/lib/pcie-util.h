#pragma once

#include <array>
#include <cstdint>
#include <linux/vfio.h>
#include <optional>
#include <string>

namespace PCIe {
class Function;

class BaseAddressRegister {
public:
  BaseAddressRegister(Function &func, unsigned index, uint64_t size);
  void map();
  void write32(uint64_t offset, uint32_t value);
  void write64(uint64_t offset, uint64_t value);
  uint32_t read32(uint64_t offset);
  uint64_t read64(uint64_t offset);

private:
  Function &mFunc;
  unsigned mIndex;
  uint64_t mSize;
  uint8_t *mBase = nullptr;
};

class Function {
public:
  Function(const std::string &deviceStr);
  ~Function();
  void *createDmaArea(uint64_t size, uint64_t iova);

  // MSI-X vector 0 via vfio-pci. The kernel programs the device's MSI-X
  // table and signals an eventfd per message. Returns false if the device
  // has no MSI-X capability (e.g. a pre-v3 bitstream).
  bool enableMsix();
  void disableMsix();
  // True if the MSI-X capability places Table/PBA at BAR0 + the given offsets
  bool checkMsixLayout(uint32_t table_off, uint32_t pba_off);
  // Wait for the next message. spin=true busy-polls the eventfd (lowest
  // latency, measures delivery rather than scheduler wake-up). Returns the
  // number of messages signalled since the last wait (0 on timeout).
  uint64_t waitMsix(int timeout_us, bool spin = true);
  // Discard messages already signalled
  void drainMsix();

  std::array<std::optional<BaseAddressRegister>, 6> BARs;
  int mDeviceFd = 0;
  int mContainerFd = 0;
  int mGroupFd = 0;
  int mMsixFd = -1;

private:
  void findIommuGroup();
  std::string mDeviceStr;
  int mMmuGroup = 0;
};

//=============================================================================
// Simulation backend - talks to sim_server over Unix socket
//=============================================================================

class SimBAR {
public:
  SimBAR(const std::string &socketPath);
  ~SimBAR();

  bool connect();
  void disconnect();
  bool isConnected() const { return mSocketFd >= 0; }

  void write32(uint64_t offset, uint32_t value);
  void write64(uint64_t offset, uint64_t value);
  uint32_t read32(uint64_t offset);
  uint64_t read64(uint64_t offset);

  void reset();
  uint64_t getStatus(); // Returns cycle count
  void shutdown();      // Tell server to exit

  // Wait for an MSI/MSI-X message (MWr to 0xFEExxxxx). Returns false on
  // timeout. cycle = simulation cycle the message reached the host.
  bool irqWait(uint32_t timeout_cycles, uint32_t *data, uint64_t *cycle);

  // DMA memory simulation
  bool dmaMap(uint64_t iova, uint64_t size);
  void dmaUnmap(uint64_t iova);
  uint64_t dmaRead(uint64_t iova); // Read from simulated host memory
  void dmaWrite(uint64_t iova, uint64_t data); // Write to simulated host memory

private:
  std::string mSocketPath;
  int mSocketFd = -1;
};

// Helper to check if running in simulation mode
bool isSimulationMode(const std::string &deviceStr);

//=============================================================================
// BAR - Abstract interface that both BaseAddressRegister and SimBAR implement
// This allows the same code to work with both real hardware and simulation
//=============================================================================

class BAR {
public:
  virtual ~BAR() = default;
  virtual void write32(uint64_t offset, uint32_t value) = 0;
  virtual void write64(uint64_t offset, uint64_t value) = 0;
  virtual uint32_t read32(uint64_t offset) = 0;
  virtual uint64_t read64(uint64_t offset) = 0;
};

// Wrapper to make BaseAddressRegister usable as BAR
class HwBAR : public BAR {
public:
  HwBAR(BaseAddressRegister &bar) : mBar(bar) {}
  void write32(uint64_t offset, uint32_t value) override {
    mBar.write32(offset, value);
  }
  void write64(uint64_t offset, uint64_t value) override {
    mBar.write64(offset, value);
  }
  uint32_t read32(uint64_t offset) override { return mBar.read32(offset); }
  uint64_t read64(uint64_t offset) override { return mBar.read64(offset); }

private:
  BaseAddressRegister &mBar;
};

// Wrapper to make SimBAR usable as BAR
class SimBARWrapper : public BAR {
public:
  SimBARWrapper(SimBAR &sim) : mSim(sim) {}
  void write32(uint64_t offset, uint32_t value) override {
    mSim.write32(offset, value);
  }
  void write64(uint64_t offset, uint64_t value) override {
    mSim.write64(offset, value);
  }
  uint32_t read32(uint64_t offset) override { return mSim.read32(offset); }
  uint64_t read64(uint64_t offset) override { return mSim.read64(offset); }

private:
  SimBAR &mSim;
};

} // namespace PCIe
