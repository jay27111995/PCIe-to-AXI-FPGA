//=============================================================================
// vfio_device.cpp - Hardware backend: vfio-pci device + IOMMU backend
//
// IOMMU backends (DMA mappings):
//   iommufd   /dev/vfio/devices/vfioN bound to /dev/iommu, one IOAS
//             (Linux >= 6.6 UAPI; compiled in when the headers have it)
//   container legacy /dev/vfio/vfio + /dev/vfio/<group>, type1(v2) IOMMU
// PCIE_IOMMU=iommufd|container forces one; default (auto) tries iommufd
// first and falls back to the container.
//
// Everything after the device fd is common: regions (BARs, config space)
// and interrupts (VFIO_DEVICE_SET_IRQS) work the same on both.
//=============================================================================
#include "pcie_device.h"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#if defined(__x86_64__)
#include <emmintrin.h>
#endif
#include <fcntl.h>
#include <linux/vfio.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#if __has_include(<linux/iommufd.h>)
#include <linux/iommufd.h>
#endif
#if defined(VFIO_DEVICE_BIND_IOMMUFD) &&                                       \
    defined(VFIO_DEVICE_ATTACH_IOMMUFD_PT) && defined(IOMMU_IOAS_MAP)
#define HAVE_IOMMUFD 1
#else
#define HAVE_IOMMUFD 0
#endif

namespace pcie {
namespace {

[[noreturn]] void fail(const std::string &what) {
  int e = errno;
  throw Error(what + ": " + strerror(e) + " (errno " + std::to_string(e) + ")");
}

std::string sysfsDev(const std::string &bdf) {
  return "/sys/bus/pci/devices/" + bdf;
}

//-----------------------------------------------------------------------------
// IOMMU backends
//-----------------------------------------------------------------------------
class IommuBackend {
public:
  virtual ~IommuBackend() = default;
  virtual int deviceFd() const = 0;
  virtual void map(void *va, uint64_t iova, size_t len) = 0;
  virtual void unmap(uint64_t iova, size_t len) = 0;
  virtual std::string name() const = 0;
};

class ContainerBackend : public IommuBackend {
public:
  explicit ContainerBackend(const std::string &bdf) {
    char buf[256];
    std::string link = sysfsDev(bdf) + "/iommu_group";
    ssize_t n = readlink(link.c_str(), buf, sizeof(buf) - 1);
    if (n < 0)
      fail("readlink " + link + " (IOMMU enabled? device exists?)");
    buf[n] = '\0';
    std::string group =
        std::string(buf).substr(std::string(buf).rfind('/') + 1);

    mContainer = ::open("/dev/vfio/vfio", O_RDWR | O_CLOEXEC);
    if (mContainer < 0)
      fail("open /dev/vfio/vfio");
    if (ioctl(mContainer, VFIO_GET_API_VERSION) != VFIO_API_VERSION)
      throw Error("VFIO: unexpected API version");
    int type = ioctl(mContainer, VFIO_CHECK_EXTENSION, VFIO_TYPE1v2_IOMMU) > 0
                   ? VFIO_TYPE1v2_IOMMU
                   : VFIO_TYPE1_IOMMU;
    if (ioctl(mContainer, VFIO_CHECK_EXTENSION, type) <= 0)
      throw Error("VFIO: no type1 IOMMU support");

    std::string gpath = "/dev/vfio/" + group;
    mGroup = ::open(gpath.c_str(), O_RDWR | O_CLOEXEC);
    if (mGroup < 0)
      fail("open " + gpath + " (device bound to vfio-pci? permissions?)");
    struct vfio_group_status st = {};
    st.argsz = sizeof(st);
    if (ioctl(mGroup, VFIO_GROUP_GET_STATUS, &st) < 0)
      fail("VFIO_GROUP_GET_STATUS");
    if (!(st.flags & VFIO_GROUP_FLAGS_VIABLE))
      throw Error("VFIO: group " + group +
                  " not viable (all devices must be bound to vfio-pci)");
    if (ioctl(mGroup, VFIO_GROUP_SET_CONTAINER, &mContainer) < 0)
      fail("VFIO_GROUP_SET_CONTAINER");
    if (ioctl(mContainer, VFIO_SET_IOMMU, type) < 0)
      fail("VFIO_SET_IOMMU");
    mDevice = ioctl(mGroup, VFIO_GROUP_GET_DEVICE_FD, bdf.c_str());
    if (mDevice < 0)
      fail("VFIO_GROUP_GET_DEVICE_FD " + bdf);
  }
  ~ContainerBackend() override {
    if (mDevice >= 0)
      close(mDevice);
    if (mGroup >= 0)
      close(mGroup);
    if (mContainer >= 0)
      close(mContainer);
  }
  int deviceFd() const override { return mDevice; }
  void map(void *va, uint64_t iova, size_t len) override {
    struct vfio_iommu_type1_dma_map m = {};
    m.argsz = sizeof(m);
    m.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE;
    m.vaddr = (uint64_t)va;
    m.iova = iova;
    m.size = len;
    if (ioctl(mContainer, VFIO_IOMMU_MAP_DMA, &m) < 0)
      fail("VFIO_IOMMU_MAP_DMA");
  }
  void unmap(uint64_t iova, size_t len) override {
    struct vfio_iommu_type1_dma_unmap u = {};
    u.argsz = sizeof(u);
    u.iova = iova;
    u.size = len;
    ioctl(mContainer, VFIO_IOMMU_UNMAP_DMA, &u);
  }
  std::string name() const override { return "vfio-container"; }

private:
  int mContainer = -1, mGroup = -1, mDevice = -1;
};

#if HAVE_IOMMUFD
class IommufdBackend : public IommuBackend {
public:
  explicit IommufdBackend(const std::string &bdf) {
    // /sys/bus/pci/devices/<bdf>/vfio-dev/vfioN -> /dev/vfio/devices/vfioN
    std::string dir = sysfsDev(bdf) + "/vfio-dev";
    std::string cdev;
    if (DIR *d = opendir(dir.c_str())) {
      while (struct dirent *e = readdir(d))
        if (!strncmp(e->d_name, "vfio", 4))
          cdev = std::string("/dev/vfio/devices/") + e->d_name;
      closedir(d);
    }
    if (cdev.empty())
      throw Error("iommufd: no VFIO device cdev in " + dir +
                  " (bound to vfio-pci? CONFIG_VFIO_DEVICE_CDEV?)");

    mIommu = ::open("/dev/iommu", O_RDWR | O_CLOEXEC);
    if (mIommu < 0)
      fail("open /dev/iommu");
    mDevice = ::open(cdev.c_str(), O_RDWR | O_CLOEXEC);
    if (mDevice < 0) {
      int e = errno;
      close(mIommu);
      mIommu = -1;
      errno = e;
      fail("open " + cdev);
    }
    try {
      struct vfio_device_bind_iommufd b = {};
      b.argsz = sizeof(b);
      b.iommufd = mIommu;
      if (ioctl(mDevice, VFIO_DEVICE_BIND_IOMMUFD, &b) < 0)
        fail("VFIO_DEVICE_BIND_IOMMUFD");
      struct iommu_ioas_alloc a = {};
      a.size = sizeof(a);
      if (ioctl(mIommu, IOMMU_IOAS_ALLOC, &a) < 0)
        fail("IOMMU_IOAS_ALLOC");
      mIoas = a.out_ioas_id;
      struct vfio_device_attach_iommufd_pt at = {};
      at.argsz = sizeof(at);
      at.pt_id = mIoas;
      if (ioctl(mDevice, VFIO_DEVICE_ATTACH_IOMMUFD_PT, &at) < 0)
        fail("VFIO_DEVICE_ATTACH_IOMMUFD_PT");
    } catch (...) {
      close(mDevice);
      close(mIommu);
      mDevice = mIommu = -1;
      throw;
    }
  }
  ~IommufdBackend() override {
    if (mDevice >= 0)
      close(mDevice); // unbinds and detaches
    if (mIommu >= 0)
      close(mIommu); // frees the IOAS and its mappings
  }
  int deviceFd() const override { return mDevice; }
  void map(void *va, uint64_t iova, size_t len) override {
    struct iommu_ioas_map m = {};
    m.size = sizeof(m);
    m.flags = IOMMU_IOAS_MAP_FIXED_IOVA | IOMMU_IOAS_MAP_READABLE |
              IOMMU_IOAS_MAP_WRITEABLE;
    m.ioas_id = mIoas;
    m.user_va = (uint64_t)va;
    m.length = len;
    m.iova = iova;
    if (ioctl(mIommu, IOMMU_IOAS_MAP, &m) < 0)
      fail("IOMMU_IOAS_MAP");
  }
  void unmap(uint64_t iova, size_t len) override {
    if (mIommu < 0)
      return;
    struct iommu_ioas_unmap u = {};
    u.size = sizeof(u);
    u.ioas_id = mIoas;
    u.iova = iova;
    u.length = len;
    ioctl(mIommu, IOMMU_IOAS_UNMAP, &u);
  }
  std::string name() const override { return "iommufd"; }

private:
  int mIommu = -1, mDevice = -1;
  uint32_t mIoas = 0;
};
#endif

std::shared_ptr<IommuBackend> openBackend(const std::string &bdf) {
  const char *env = getenv("PCIE_IOMMU");
  std::string mode = env ? env : "auto";
  if (mode == "container")
    return std::make_shared<ContainerBackend>(bdf);
#if HAVE_IOMMUFD
  if (mode == "iommufd")
    return std::make_shared<IommufdBackend>(bdf);
  if (mode == "auto") {
    if (access("/dev/iommu", F_OK) == 0) {
      try {
        return std::make_shared<IommufdBackend>(bdf);
      } catch (const Error &e) {
        fprintf(stderr, "iommufd unavailable (%s), using VFIO container\n",
                e.what());
      }
    }
    return std::make_shared<ContainerBackend>(bdf);
  }
#else
  if (mode == "iommufd")
    throw Error("PCIE_IOMMU=iommufd: not compiled in (kernel headers "
                "without the iommufd UAPI)");
  if (mode == "auto")
    return std::make_shared<ContainerBackend>(bdf);
#endif
  throw Error("PCIE_IOMMU=" + mode + ": expected auto, iommufd or container");
}

//-----------------------------------------------------------------------------
// BAR
//-----------------------------------------------------------------------------
class VfioBar : public Bar {
public:
  VfioBar(int devfd, unsigned index) {
    struct vfio_region_info r = {};
    r.argsz = sizeof(r);
    r.index = index;
    if (ioctl(devfd, VFIO_DEVICE_GET_REGION_INFO, &r) < 0)
      fail("VFIO_DEVICE_GET_REGION_INFO BAR" + std::to_string(index));
    if (r.size == 0)
      throw Error("BAR" + std::to_string(index) + " not implemented");
    if (!(r.flags & VFIO_REGION_INFO_FLAG_MMAP))
      throw Error("BAR" + std::to_string(index) + " not mmap-able");
    void *p = mmap(nullptr, r.size, PROT_READ | PROT_WRITE, MAP_SHARED, devfd,
                   r.offset);
    if (p == MAP_FAILED)
      fail("mmap BAR" + std::to_string(index));
    mBase = static_cast<uint8_t *>(p);
    mSize = r.size;
  }
  ~VfioBar() override { munmap(mBase, mSize); }
  uint32_t read32(uint64_t off) override {
    check(off, 4);
    return *reinterpret_cast<volatile uint32_t *>(mBase + off);
  }
  uint64_t read64(uint64_t off) override {
    check(off, 8);
    return *reinterpret_cast<volatile uint64_t *>(mBase + off);
  }
  void write32(uint64_t off, uint32_t v) override {
    check(off, 4);
    *reinterpret_cast<volatile uint32_t *>(mBase + off) = v;
  }
  void write64(uint64_t off, uint64_t v) override {
    check(off, 8);
    *reinterpret_cast<volatile uint64_t *>(mBase + off) = v;
  }
  uint64_t size() const override { return mSize; }

private:
  void check(uint64_t off, unsigned n) const {
    if (off + n > mSize || (off & (n - 1))) {
      char m[96];
      snprintf(m, sizeof(m), "BAR access out of range or unaligned: 0x%lx",
               (unsigned long)off);
      throw Error(m);
    }
  }
  uint8_t *mBase = nullptr;
  uint64_t mSize = 0;
};

//-----------------------------------------------------------------------------
// DMA buffer: shared anonymous memory, pre-faulted, mapped at a fixed IOVA
//-----------------------------------------------------------------------------
class HostDmaBuffer : public DmaBuffer {
public:
  HostDmaBuffer(std::shared_ptr<IommuBackend> be, size_t size, uint64_t iova)
      : mBe(std::move(be)) {
    size_t page = sysconf(_SC_PAGESIZE);
    mSize = (size + page - 1) & ~(page - 1);
    void *p = mmap(nullptr, mSize, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    if (p == MAP_FAILED)
      fail("mmap DMA buffer");
    mVa = p;
    mIova = iova ? iova : (uint64_t)p;
    try {
      mBe->map(mVa, mIova, mSize);
    } catch (...) {
      munmap(mVa, mSize);
      throw;
    }
  }
  ~HostDmaBuffer() override {
    mBe->unmap(mIova, mSize);
    munmap(mVa, mSize);
  }
  uint64_t iova() const override { return mIova; }
  size_t size() const override { return mSize; }
  uint64_t read64(size_t off) override { return *ptr(off); }
  void write64(size_t off, uint64_t v) override { *ptr(off) = v; }
  void fill(uint64_t v) override {
    for (size_t off = 0; off < mSize; off += 8)
      *ptr(off) = v;
  }
  void *data() override { return mVa; }
  void flush() override {
#if defined(__x86_64__)
    for (size_t off = 0; off < mSize; off += 64)
      _mm_clflush(static_cast<uint8_t *>(mVa) + off);
    _mm_mfence();
#endif
  }
  bool waitChange(size_t off, uint64_t old, int timeout_us,
                  uint64_t *now) override {
    volatile uint64_t *p = ptr(off);
    uint64_t v = *p;
    if (v == old) {
      struct timespec t0, t;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      for (unsigned spins = 0;; spins++) {
        v = *p;
        if (v != old)
          break;
        if ((spins & 255) == 0) { // check the clock every 256 polls
          clock_gettime(CLOCK_MONOTONIC, &t);
          if ((t.tv_sec - t0.tv_sec) * 1000000L +
                  (t.tv_nsec - t0.tv_nsec) / 1000 >=
              timeout_us)
            return false;
        }
      }
    }
    if (now)
      *now = v;
    return true;
  }

private:
  volatile uint64_t *ptr(size_t off) {
    if (off + 8 > mSize || (off & 7))
      throw Error("DMA buffer access out of range: offset " +
                  std::to_string(off));
    return reinterpret_cast<volatile uint64_t *>(static_cast<uint8_t *>(mVa) +
                                                 off);
  }
  std::shared_ptr<IommuBackend> mBe;
  void *mVa = nullptr;
  size_t mSize = 0;
  uint64_t mIova = 0;
};

//-----------------------------------------------------------------------------
// MSI-X through VFIO_DEVICE_SET_IRQS, one eventfd per vector
//-----------------------------------------------------------------------------
class VfioMsix : public Msix {
public:
  explicit VfioMsix(int devfd) : mDev(devfd) {}
  ~VfioMsix() override { disable(); }

  MsixLayout layout() override {
    MsixLayout l;
    struct vfio_region_info cfg = {};
    cfg.argsz = sizeof(cfg);
    cfg.index = VFIO_PCI_CONFIG_REGION_INDEX;
    if (ioctl(mDev, VFIO_DEVICE_GET_REGION_INFO, &cfg) < 0)
      fail("VFIO_DEVICE_GET_REGION_INFO config");
    auto rd = [&](uint32_t off, void *buf, size_t n) {
      return pread(mDev, buf, n, cfg.offset + off) == (ssize_t)n;
    };
    uint8_t ptr = 0;
    if (!rd(0x34, &ptr, 1))
      return l;
    for (int guard = 0; ptr >= 0x40 && guard < 48; guard++) {
      uint8_t id = 0, next = 0;
      if (!rd(ptr, &id, 1) || !rd(ptr + 1, &next, 1))
        break;
      if (id == 0x11) { // MSI-X
        uint16_t ctrl = 0;
        uint32_t table = 0, pba = 0;
        if (!rd(ptr + 2, &ctrl, 2) || !rd(ptr + 4, &table, 4) ||
            !rd(ptr + 8, &pba, 4))
          break;
        l.present = true;
        l.count = (ctrl & 0x7FF) + 1;
        l.table_bar = table & 7;
        l.table_off = table & ~7u;
        l.pba_bar = pba & 7;
        l.pba_off = pba & ~7u;
        break;
      }
      ptr = next;
    }
    return l;
  }

  void enable(unsigned n) override {
    disable();
    struct vfio_irq_info info = {};
    info.argsz = sizeof(info);
    info.index = VFIO_PCI_MSIX_IRQ_INDEX;
    if (ioctl(mDev, VFIO_DEVICE_GET_IRQ_INFO, &info) < 0)
      fail("VFIO_DEVICE_GET_IRQ_INFO MSI-X");
    if (n == 0 || info.count < n)
      throw Error("MSI-X: " + std::to_string(n) + " vector(s) requested, " +
                  std::to_string(info.count) + " available");
    std::vector<int32_t> fds;
    for (unsigned v = 0; v < n; v++) {
      int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
      if (fd < 0) {
        for (int f : fds)
          close(f);
        fail("eventfd");
      }
      fds.push_back(fd);
    }
    std::vector<uint8_t> buf(sizeof(struct vfio_irq_set) + n * sizeof(int32_t));
    auto *set = reinterpret_cast<struct vfio_irq_set *>(buf.data());
    set->argsz = buf.size();
    set->flags = VFIO_IRQ_SET_DATA_EVENTFD | VFIO_IRQ_SET_ACTION_TRIGGER;
    set->index = VFIO_PCI_MSIX_IRQ_INDEX;
    set->start = 0;
    set->count = n;
    memcpy(set->data, fds.data(), n * sizeof(int32_t));
    if (ioctl(mDev, VFIO_DEVICE_SET_IRQS, set) < 0) {
      int e = errno;
      for (int f : fds)
        close(f);
      errno = e;
      fail("VFIO_DEVICE_SET_IRQS MSI-X");
    }
    mFds = fds;
  }

  void disable() override {
    if (mFds.empty())
      return;
    struct vfio_irq_set set = {};
    set.argsz = sizeof(set);
    set.flags = VFIO_IRQ_SET_DATA_NONE | VFIO_IRQ_SET_ACTION_TRIGGER;
    set.index = VFIO_PCI_MSIX_IRQ_INDEX;
    set.count = 0; // disable all vectors
    ioctl(mDev, VFIO_DEVICE_SET_IRQS, &set);
    for (int f : mFds)
      close(f);
    mFds.clear();
  }

  bool enabled() const override { return !mFds.empty(); }

  uint64_t wait(unsigned vec, int timeout_us, bool spin) override {
    int fd = fdOf(vec);
    uint64_t n = 0;
    if (spin) {
      struct timespec t0, t;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      do {
        if (read(fd, &n, sizeof(n)) == sizeof(n))
          return n;
        clock_gettime(CLOCK_MONOTONIC, &t);
      } while ((t.tv_sec - t0.tv_sec) * 1000000L +
                   (t.tv_nsec - t0.tv_nsec) / 1000 <
               timeout_us);
      return 0;
    }
    struct pollfd pfd = {fd, POLLIN, 0};
    if (poll(&pfd, 1, (timeout_us + 999) / 1000) == 1 &&
        read(fd, &n, sizeof(n)) == sizeof(n))
      return n;
    return 0;
  }

  void drain(unsigned vec) override {
    uint64_t n;
    int fd = fdOf(vec);
    while (read(fd, &n, sizeof(n)) == sizeof(n)) {
    }
  }

private:
  int fdOf(unsigned vec) const {
    if (vec >= mFds.size())
      throw Error("MSI-X vector " + std::to_string(vec) + " not enabled");
    return mFds[vec];
  }
  int mDev;
  std::vector<int> mFds;
};

//-----------------------------------------------------------------------------
// Device
//-----------------------------------------------------------------------------
class VfioDevice : public Device {
public:
  explicit VfioDevice(const std::string &bdf) : mBdf(bdf) {
    mBe = openBackend(bdf);
    int dev = mBe->deviceFd();
    struct vfio_device_info info = {};
    info.argsz = sizeof(info);
    if (ioctl(dev, VFIO_DEVICE_GET_INFO, &info) < 0)
      fail("VFIO_DEVICE_GET_INFO");
    enableCommand(dev);
    mMsix = std::make_unique<VfioMsix>(dev);
  }
  ~VfioDevice() override {
    mMsix.reset();
    for (auto &b : mBars)
      b.reset();
    // mBe (and the device fd) last; DMA buffers keep their own reference
  }

  Bar &bar(unsigned index) override {
    if (index >= mBars.size())
      throw Error("BAR index " + std::to_string(index) + " out of range");
    if (!mBars[index])
      mBars[index] = std::make_unique<VfioBar>(mBe->deviceFd(), index);
    return *mBars[index];
  }
  std::unique_ptr<DmaBuffer> allocDma(size_t size, uint64_t iova) override {
    return std::make_unique<HostDmaBuffer>(mBe, size, iova);
  }
  Msix &msix() override { return *mMsix; }
  std::string backend() const override { return mBe->name(); }

private:
  // Memory Space + Bus Master (and I/O Space, as before)
  static void enableCommand(int dev) {
    struct vfio_region_info cfg = {};
    cfg.argsz = sizeof(cfg);
    cfg.index = VFIO_PCI_CONFIG_REGION_INDEX;
    if (ioctl(dev, VFIO_DEVICE_GET_REGION_INFO, &cfg) < 0)
      fail("VFIO_DEVICE_GET_REGION_INFO config");
    uint16_t cmd = 0;
    if (pread(dev, &cmd, 2, cfg.offset + 0x04) != 2)
      fail("read PCI Command register");
    cmd |= 0x07;
    if (pwrite(dev, &cmd, 2, cfg.offset + 0x04) != 2)
      fail("write PCI Command register");
    printf("PCI Command register set to 0x%04x\n", cmd);
  }

  std::string mBdf;
  std::shared_ptr<IommuBackend> mBe;
  std::array<std::unique_ptr<Bar>, 6> mBars;
  std::unique_ptr<VfioMsix> mMsix;
};

} // namespace

std::unique_ptr<Device> openVfioDevice(const std::string &bdf) {
  return std::make_unique<VfioDevice>(bdf);
}

} // namespace pcie
