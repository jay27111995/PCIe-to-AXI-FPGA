#include "pcie-util.h"
#include "sim_protocol.h"
#include <assert.h>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

void PCIe::Function::findIommuGroup() {
  std::string iommuGroupPath =
      "/sys/bus/pci/devices/" + mDeviceStr + "/iommu_group";
  char buf[256];
  size_t size = readlink(iommuGroupPath.c_str(), buf, sizeof(buf) - 1);
  assert(size < sizeof(buf));
  buf[size] = '\0';
  std::string str(buf);
  mMmuGroup = std::stoi(str.substr(str.rfind("/") + 1));
}

PCIe::Function::Function(const std::string &deviceStr) : mDeviceStr(deviceStr) {
  findIommuGroup();

  struct vfio_group_status group_status = {.argsz = sizeof(group_status)};

  mContainerFd = open("/dev/vfio/vfio", O_RDWR);
  assert(ioctl(mContainerFd, VFIO_GET_API_VERSION) == VFIO_API_VERSION);
  assert(ioctl(mContainerFd, VFIO_CHECK_EXTENSION, VFIO_TYPE1_IOMMU));

  char tmpstr[32];
  snprintf(tmpstr, sizeof(tmpstr), "/dev/vfio/%d", mMmuGroup);
  mGroupFd = open(tmpstr, O_RDWR);

  ioctl(mGroupFd, VFIO_GROUP_GET_STATUS, &group_status);
  assert(group_status.flags & VFIO_GROUP_FLAGS_VIABLE);

  ioctl(mGroupFd, VFIO_GROUP_SET_CONTAINER, &mContainerFd);
  ioctl(mContainerFd, VFIO_SET_IOMMU, VFIO_TYPE1_IOMMU);

  mDeviceFd = ioctl(mGroupFd, VFIO_GROUP_GET_DEVICE_FD, mDeviceStr.c_str());
  assert(mDeviceFd != -1);

  struct vfio_device_info device_info = {.argsz = sizeof(device_info)};
  assert(ioctl(mDeviceFd, VFIO_DEVICE_GET_INFO, &device_info) != -1);

  for (unsigned idx = 0; idx < BARs.size(); idx++) {
    struct vfio_region_info reg = {.argsz = sizeof(reg)};
    reg.index = idx;
    ioctl(mDeviceFd, VFIO_DEVICE_GET_REGION_INFO, &reg);
    if (reg.size > 0) {
      BARs[idx].emplace(*this, idx, reg.size);
    }
  }
}

PCIe::Function::~Function() { disableMsix(); }

bool PCIe::Function::checkMsixLayout(uint32_t table_off, uint32_t pba_off) {
  struct vfio_region_info cfg = {.argsz = sizeof(cfg)};
  cfg.index = VFIO_PCI_CONFIG_REGION_INDEX;
  if (ioctl(mDeviceFd, VFIO_DEVICE_GET_REGION_INFO, &cfg) < 0) {
    perror("MSI-X: config region");
    return false;
  }
  auto rd = [&](uint32_t off, void *buf, size_t n) {
    return pread(mDeviceFd, buf, n, cfg.offset + off) == (ssize_t)n;
  };
  // Walk the standard capability list for MSI-X (ID 0x11)
  uint8_t ptr = 0;
  if (!rd(0x34, &ptr, 1))
    return false;
  for (int guard = 0; ptr >= 0x40 && guard < 48; guard++) {
    uint8_t id = 0, next = 0;
    if (!rd(ptr, &id, 1) || !rd(ptr + 1, &next, 1))
      return false;
    if (id == 0x11) {
      uint32_t table = 0, pba = 0;
      if (!rd(ptr + 4, &table, 4) || !rd(ptr + 8, &pba, 4))
        return false;
      uint32_t t_bir = table & 7, t_off = table & ~7u;
      uint32_t p_bir = pba & 7, p_off = pba & ~7u;
      bool ok =
          t_bir == 0 && p_bir == 0 && t_off == table_off && p_off == pba_off;
      if (!ok)
        fprintf(stderr,
                "MSI-X: capability has Table BAR%u+0x%x, PBA BAR%u+0x%x; "
                "design expects BAR0+0x%x / BAR0+0x%x - refusing to enable\n",
                t_bir, t_off, p_bir, p_off, table_off, pba_off);
      return ok;
    }
    ptr = next;
  }
  fprintf(stderr, "MSI-X: no MSI-X capability (bitstream before v3?)\n");
  return false;
}

bool PCIe::Function::enableMsix() {
  // The design's MSI-X Table/PBA live at BAR0 0x8000/0x8800. Refuse if the
  // capability points elsewhere (e.g. wrong IP offsets): the kernel would
  // write the vector table into whatever register block is there.
  if (!checkMsixLayout(0x8000, 0x8800))
    return false;

  struct vfio_irq_info info = {.argsz = sizeof(info)};
  info.index = VFIO_PCI_MSIX_IRQ_INDEX;
  if (ioctl(mDeviceFd, VFIO_DEVICE_GET_IRQ_INFO, &info) < 0 || info.count < 1) {
    fprintf(stderr, "MSI-X: device has no MSI-X vectors (bitstream without the "
                    "MSI-X capability?)\n");
    return false;
  }
  if (mMsixFd < 0)
    mMsixFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (mMsixFd < 0) {
    perror("MSI-X: eventfd");
    return false;
  }

  // One vector (0), signalled through mMsixFd
  std::vector<uint8_t> buf(sizeof(struct vfio_irq_set) + sizeof(int32_t));
  auto *set = reinterpret_cast<struct vfio_irq_set *>(buf.data());
  set->argsz = buf.size();
  set->flags = VFIO_IRQ_SET_DATA_EVENTFD | VFIO_IRQ_SET_ACTION_TRIGGER;
  set->index = VFIO_PCI_MSIX_IRQ_INDEX;
  set->start = 0;
  set->count = 1;
  int32_t fd = mMsixFd;
  memcpy(set->data, &fd, sizeof(fd));
  if (ioctl(mDeviceFd, VFIO_DEVICE_SET_IRQS, set) < 0) {
    perror("MSI-X: VFIO_DEVICE_SET_IRQS");
    return false;
  }
  printf("MSI-X enabled: %u vector(s) available, using vector 0\n", info.count);
  return true;
}

void PCIe::Function::disableMsix() {
  if (mMsixFd < 0)
    return;
  struct vfio_irq_set set = {.argsz = sizeof(set)};
  set.flags = VFIO_IRQ_SET_DATA_NONE | VFIO_IRQ_SET_ACTION_TRIGGER;
  set.index = VFIO_PCI_MSIX_IRQ_INDEX;
  set.start = 0;
  set.count = 0; // disable all
  ioctl(mDeviceFd, VFIO_DEVICE_SET_IRQS, &set);
  close(mMsixFd);
  mMsixFd = -1;
}

uint64_t PCIe::Function::waitMsix(int timeout_us, bool spin) {
  if (mMsixFd < 0)
    return 0;
  uint64_t n = 0;
  if (spin) {
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do {
      if (read(mMsixFd, &n, sizeof(n)) == sizeof(n))
        return n;
      clock_gettime(CLOCK_MONOTONIC, &t);
    } while ((t.tv_sec - t0.tv_sec) * 1000000L +
                 (t.tv_nsec - t0.tv_nsec) / 1000 <
             timeout_us);
    return 0;
  }
  struct pollfd pfd = {mMsixFd, POLLIN, 0};
  int timeout_ms = (timeout_us + 999) / 1000;
  if (poll(&pfd, 1, timeout_ms) == 1 &&
      read(mMsixFd, &n, sizeof(n)) == sizeof(n))
    return n;
  return 0;
}

void PCIe::Function::drainMsix() {
  uint64_t n;
  while (mMsixFd >= 0 && read(mMsixFd, &n, sizeof(n)) == sizeof(n)) {
  }
}

void *PCIe::Function::createDmaArea(uint64_t size, uint64_t iova) {
  uint64_t page_size = sysconf(_SC_PAGESIZE);
  size = (size + page_size - 1) & ~(page_size - 1);

  void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

  struct vfio_iommu_type1_dma_map dma_map = {.argsz = sizeof(dma_map)};
  dma_map.size = size;
  dma_map.vaddr = (uint64_t)p;
  dma_map.iova = iova ? iova : dma_map.vaddr;
  dma_map.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE;

  int rcode = ioctl(mContainerFd, VFIO_IOMMU_MAP_DMA, &dma_map);
  assert(rcode != -1);

  return p;
}

PCIe::BaseAddressRegister::BaseAddressRegister(Function &func, unsigned index,
                                               uint64_t size)
    : mFunc(func), mIndex(index), mSize(size) {}

void PCIe::BaseAddressRegister::map() {
  // Enable Memory Space and Bus Master in PCI Command register
  struct vfio_region_info cfg_reg = {.argsz = sizeof(cfg_reg)};
  cfg_reg.index = VFIO_PCI_CONFIG_REGION_INDEX;
  ioctl(mFunc.mDeviceFd, VFIO_DEVICE_GET_REGION_INFO, &cfg_reg);

  // Read current command register (offset 0x04)
  uint16_t cmd;
  if (pread(mFunc.mDeviceFd, &cmd, 2, cfg_reg.offset + 0x04) != 2) {
    perror("pread PCI command register");
  }
  // Set bit 1 (Memory Space) and bit 2 (Bus Master)
  cmd |= 0x07; // Enable I/O, Memory, and Bus Master
  if (pwrite(mFunc.mDeviceFd, &cmd, 2, cfg_reg.offset + 0x04) != 2) {
    perror("pwrite PCI command register");
  }

  printf("PCI Command register set to 0x%04x\n", cmd);

  struct vfio_region_info reg = {.argsz = sizeof(reg)};
  reg.index = mIndex;
  ioctl(mFunc.mDeviceFd, VFIO_DEVICE_GET_REGION_INFO, &reg);
  void *p = mmap(NULL, reg.size, PROT_READ | PROT_WRITE, MAP_SHARED,
                 mFunc.mDeviceFd, reg.offset);
  if (p == MAP_FAILED) {
    // e.g. a kernel that refuses to mmap the page holding the MSI-X table
    perror("mmap BAR");
    assert(p != MAP_FAILED);
  }
  mBase = reinterpret_cast<uint8_t *>(p);
}

void PCIe::BaseAddressRegister::write32(uint64_t offset, uint32_t value) {
  assert(offset < (mSize - 3));
  *reinterpret_cast<volatile uint32_t *>(mBase + offset) = value;
}

void PCIe::BaseAddressRegister::write64(uint64_t offset, uint64_t value) {
  assert(offset < (mSize - 7));
  *reinterpret_cast<volatile uint64_t *>(mBase + offset) = value;
}

uint32_t PCIe::BaseAddressRegister::read32(uint64_t offset) {
  assert(offset < (mSize - 3));
  return *reinterpret_cast<volatile uint32_t *>(mBase + offset);
}

uint64_t PCIe::BaseAddressRegister::read64(uint64_t offset) {
  assert(offset < (mSize - 7));
  return *reinterpret_cast<volatile uint64_t *>(mBase + offset);
}

//=============================================================================
// Simulation backend implementation
//=============================================================================

bool PCIe::isSimulationMode(const std::string &deviceStr) {
  return deviceStr == "sim" || deviceStr == "simulation";
}

PCIe::SimBAR::SimBAR(const std::string &socketPath) : mSocketPath(socketPath) {}

PCIe::SimBAR::~SimBAR() { disconnect(); }

bool PCIe::SimBAR::connect() {
  if (mSocketFd >= 0)
    return true; // Already connected

  mSocketFd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (mSocketFd < 0) {
    perror("SimBAR: socket");
    return false;
  }

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, mSocketPath.c_str(), sizeof(addr.sun_path) - 1);

  if (::connect(mSocketFd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    perror("SimBAR: connect");
    close(mSocketFd);
    mSocketFd = -1;
    return false;
  }

  return true;
}

void PCIe::SimBAR::disconnect() {
  if (mSocketFd >= 0) {
    close(mSocketFd);
    mSocketFd = -1;
  }
}

void PCIe::SimBAR::write32(uint64_t offset, uint32_t value) {
  if (!isConnected()) {
    fprintf(stderr, "SimBAR: not connected\n");
    return;
  }

  SimRequest req = {};
  req.cmd = SIM_CMD_WRITE32;
  req.offset = offset;
  req.data = value;

  if (write(mSocketFd, &req, sizeof(req)) != sizeof(req)) {
    perror("SimBAR: write32 send");
    return;
  }

  SimResponse resp;
  if (read(mSocketFd, &resp, sizeof(resp)) != sizeof(resp)) {
    perror("SimBAR: write32 recv");
    return;
  }

  if (resp.status != SIM_OK) {
    fprintf(stderr, "SimBAR: write32 error: status=%d\n", resp.status);
  }
}

void PCIe::SimBAR::write64(uint64_t offset, uint64_t value) {
  if (!isConnected()) {
    fprintf(stderr, "SimBAR: not connected\n");
    return;
  }

  SimRequest req = {};
  req.cmd = SIM_CMD_WRITE64;
  req.offset = offset;
  req.data = value;

  if (write(mSocketFd, &req, sizeof(req)) != sizeof(req)) {
    perror("SimBAR: write64 send");
    return;
  }

  SimResponse resp;
  if (read(mSocketFd, &resp, sizeof(resp)) != sizeof(resp)) {
    perror("SimBAR: write64 recv");
    return;
  }

  if (resp.status != SIM_OK) {
    fprintf(stderr, "SimBAR: write64 error: status=%d\n", resp.status);
  }
}

uint32_t PCIe::SimBAR::read32(uint64_t offset) {
  if (!isConnected()) {
    fprintf(stderr, "SimBAR: not connected\n");
    return 0xFFFFFFFF;
  }

  SimRequest req = {};
  req.cmd = SIM_CMD_READ32;
  req.offset = offset;

  if (write(mSocketFd, &req, sizeof(req)) != sizeof(req)) {
    perror("SimBAR: read32 send");
    return 0xFFFFFFFF;
  }

  SimResponse resp;
  if (read(mSocketFd, &resp, sizeof(resp)) != sizeof(resp)) {
    perror("SimBAR: read32 recv");
    return 0xFFFFFFFF;
  }

  if (resp.status != SIM_OK) {
    fprintf(stderr, "SimBAR: read32 error: status=%d\n", resp.status);
    return 0xFFFFFFFF;
  }

  return (uint32_t)resp.data;
}

uint64_t PCIe::SimBAR::read64(uint64_t offset) {
  if (!isConnected()) {
    fprintf(stderr, "SimBAR: not connected\n");
    return 0xFFFFFFFFFFFFFFFFULL;
  }

  SimRequest req = {};
  req.cmd = SIM_CMD_READ64;
  req.offset = offset;

  if (write(mSocketFd, &req, sizeof(req)) != sizeof(req)) {
    perror("SimBAR: read64 send");
    return 0xFFFFFFFFFFFFFFFFULL;
  }

  SimResponse resp;
  if (read(mSocketFd, &resp, sizeof(resp)) != sizeof(resp)) {
    perror("SimBAR: read64 recv");
    return 0xFFFFFFFFFFFFFFFFULL;
  }

  if (resp.status != SIM_OK) {
    fprintf(stderr, "SimBAR: read64 error: status=%d\n", resp.status);
    return 0xFFFFFFFFFFFFFFFFULL;
  }

  return resp.data;
}

// Helper to suppress warn_unused_result - GCC 13+ ignores (void) cast
#define IGNORE_RESULT(x)                                                       \
  do {                                                                         \
    if (x) { /* unused */                                                      \
    }                                                                          \
  } while (0)

void PCIe::SimBAR::reset() {
  if (!isConnected())
    return;

  SimRequest req = {};
  req.cmd = SIM_CMD_RESET;

  IGNORE_RESULT(write(mSocketFd, &req, sizeof(req)));

  SimResponse resp;
  IGNORE_RESULT(read(mSocketFd, &resp, sizeof(resp)));
}

uint64_t PCIe::SimBAR::getStatus() {
  if (!isConnected())
    return 0;

  SimRequest req = {};
  req.cmd = SIM_CMD_STATUS;

  IGNORE_RESULT(write(mSocketFd, &req, sizeof(req)));

  SimResponse resp;
  IGNORE_RESULT(read(mSocketFd, &resp, sizeof(resp)));

  return resp.data;
}

void PCIe::SimBAR::shutdown() {
  if (!isConnected())
    return;

  SimRequest req = {};
  req.cmd = SIM_CMD_EXIT;

  IGNORE_RESULT(write(mSocketFd, &req, sizeof(req)));

  SimResponse resp;
  IGNORE_RESULT(read(mSocketFd, &resp, sizeof(resp)));

  disconnect();
}

bool PCIe::SimBAR::irqWait(uint32_t timeout_cycles, uint32_t *data,
                           uint64_t *cycle) {
  if (!isConnected())
    return false;

  SimRequest req = {};
  req.cmd = SIM_CMD_IRQ_WAIT;
  req.offset = timeout_cycles;

  if (write(mSocketFd, &req, sizeof(req)) != sizeof(req)) {
    perror("SimBAR: irqWait send");
    return false;
  }
  SimResponse resp;
  if (read(mSocketFd, &resp, sizeof(resp)) != sizeof(resp)) {
    perror("SimBAR: irqWait recv");
    return false;
  }
  if (resp.status != SIM_OK)
    return false;
  if (data)
    *data = resp.reserved;
  if (cycle)
    *cycle = resp.data;
  return true;
}

bool PCIe::SimBAR::dmaMap(uint64_t iova, uint64_t size) {
  if (!isConnected())
    return false;

  SimRequest req = {};
  req.cmd = SIM_CMD_DMA_MAP;
  req.offset = iova & 0xFFFFFFFF;
  req.reserved[0] = (iova >> 32) & 0xFFFFFFFF;
  req.data = size;

  if (write(mSocketFd, &req, sizeof(req)) != sizeof(req)) {
    perror("SimBAR: dmaMap send");
    return false;
  }

  SimResponse resp;
  if (read(mSocketFd, &resp, sizeof(resp)) != sizeof(resp)) {
    perror("SimBAR: dmaMap recv");
    return false;
  }

  return resp.status == SIM_OK;
}

void PCIe::SimBAR::dmaUnmap(uint64_t iova) {
  if (!isConnected())
    return;

  SimRequest req = {};
  req.cmd = SIM_CMD_DMA_UNMAP;
  req.offset = iova & 0xFFFFFFFF;
  req.reserved[0] = (iova >> 32) & 0xFFFFFFFF;

  IGNORE_RESULT(write(mSocketFd, &req, sizeof(req)));

  SimResponse resp;
  IGNORE_RESULT(read(mSocketFd, &resp, sizeof(resp)));
}

uint64_t PCIe::SimBAR::dmaRead(uint64_t iova) {
  if (!isConnected())
    return 0xDEADDEADDEADDEADULL;

  SimRequest req = {};
  req.cmd = SIM_CMD_DMA_READ;
  req.offset = iova & 0xFFFFFFFF;
  req.reserved[0] = (iova >> 32) & 0xFFFFFFFF;

  if (write(mSocketFd, &req, sizeof(req)) != sizeof(req)) {
    perror("SimBAR: dmaRead send");
    return 0xDEADDEADDEADDEADULL;
  }

  SimResponse resp;
  if (read(mSocketFd, &resp, sizeof(resp)) != sizeof(resp)) {
    perror("SimBAR: dmaRead recv");
    return 0xDEADDEADDEADDEADULL;
  }

  return resp.data;
}

void PCIe::SimBAR::dmaWrite(uint64_t iova, uint64_t data) {
  if (!isConnected())
    return;

  SimRequest req = {};
  req.cmd = SIM_CMD_DMA_WRITE;
  req.offset = iova & 0xFFFFFFFF;
  req.reserved[0] = (iova >> 32) & 0xFFFFFFFF;
  req.data = data;

  if (write(mSocketFd, &req, sizeof(req)) != sizeof(req)) {
    perror("SimBAR: dmaWrite send");
    return;
  }

  SimResponse resp;
  IGNORE_RESULT(read(mSocketFd, &resp, sizeof(resp)));
}
