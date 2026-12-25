#include "hakios-metal/gpu.hpp"
#include "hakios-metal/pm4.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace hakios::metal {

namespace {
constexpr uint64_t kPage = 0x4000;  // Darwin's page; the driver rounds to its own (4 KB) inside it

MsmTimespec deadline(Transport& t, int64_t ns) {
    // the driver takes a deadline, not a length: a time of the clock that goes on while the machine sleeps
    // (mach_continuous_time, which is Darwin's CLOCK_MONOTONIC), as Linux's msm takes one of CLOCK_MONOTONIC
    if (ns < 0) {
        ns = 0;
    }
    int64_t at = t.nowNs() + ns;
    return MsmTimespec{at / 1000000000, at % 1000000000};
}
}  // namespace

int Gpu::param(uint32_t which, uint64_t* value) {
    MsmParam p{};
    p.pipe = kPipe3D;
    p.param = which;
    int e = t_->call(kGetParam, &p, sizeof(p));
    if (e == 0) {
        *value = p.value;
    }
    return e;
}

uint32_t Gpu::chipId() {
    uint64_t v = 0;
    return param(kParamChipId, &v) == 0 ? uint32_t(v) : 0;
}

uint64_t Gpu::faults() {
    uint64_t v = 0;
    return param(kParamFaults, &v) == 0 ? v : 0;
}

std::unique_ptr<Bo> Gpu::newBo(uint64_t size, uint32_t flags, int* error, bool zero, bool* reused) {
    *error = 0;
    if (reused != nullptr) *reused = false;
    if (size == 0) {
        *error = EINVAL;
        return nullptr;
    }
    const uint64_t want = (size + kPage - 1) & ~(kPage - 1);
    if (poolEnabled_) {
        PooledBo found{};
        bool hit = false;
        {
            std::lock_guard<std::mutex> g(poolLock_);
            size_t bestIdx = pool_.size();
            const uint64_t maxAccept = want >= 65536 ? want + (want >> 2) : want;
            for (size_t i = pool_.size(); i > 0; --i) {
                const PooledBo& p = pool_[i - 1];
                if (p.flags != flags || p.size < want || p.size > maxAccept) continue;
                if (p.size == want) {
                    bestIdx = i - 1;
                    break;
                }
                if (bestIdx == pool_.size() || p.size < pool_[bestIdx].size) {
                    bestIdx = i - 1;
                }
            }
            if (bestIdx != pool_.size()) {
                found = pool_[bestIdx];
                pool_.erase(pool_.begin() + ptrdiff_t(bestIdx));
                poolBytes_ -= found.size;
                hit = true;
            }
        }
        if (hit) {
            if (zero && found.cpu != nullptr) {
                memset(found.cpu, 0, found.size);
            }
            std::unique_ptr<Bo> bo(new Bo(*this, found.handle, found.size, found.iova, found.cpu, flags));
            bo->counted_ = true;
            bo->poolable_ = true;
            allocated_ += found.size;
            if (reused != nullptr) *reused = true;
            return bo;
        }
    }
    MsmGemNew n{};
    n.size = want;
    n.flags = flags;
    if ((*error = t_->call(kGemNew, &n, sizeof(n))) != 0) {
        return nullptr;
    }
    MsmGemInfo info{};
    info.handle = n.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{n.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    void* cpu = t_->map(n.handle, n.size);
    if (cpu == nullptr) {
        DrmGemClose c{n.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        *error = ENOMEM;
        return nullptr;
    }
    std::unique_ptr<Bo> bo(new Bo(*this, n.handle, n.size, info.value, cpu, flags));
    bo->counted_ = true;
    bo->poolable_ = true;
    allocated_ += n.size;
    return bo;
}

std::unique_ptr<Bo> Gpu::surfaceBo(uint32_t surfaceId, SurfaceInfo* out, int* error) {
    HakiosSurface s{};
    s.surface = surfaceId;
    if ((*error = t_->call(kHakiosSurface, &s, sizeof(s))) != 0) {
        return nullptr;
    }
    MsmGemInfo info{};
    info.handle = s.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{s.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    *out = SurfaceInfo{s.size, s.offset, s.rowBytes, s.width, s.height, s.pixelFormat, s.planes};
    return std::unique_ptr<Bo>(new Bo(*this, s.handle, s.size, info.value, t_->map(s.handle, s.size)));
}

void Gpu::disown(Bo& bo) {
    if (bo.cpu_ != nullptr) {
        t_->unmap(bo.handle_, bo.cpu_);
        bo.cpu_ = nullptr;
    }
    bo.owned_ = false;
    if (bo.counted_) {
        allocated_ -= bo.size_;
        bo.counted_ = false;
    }
}

void Gpu::disown(std::unique_ptr<Bo> bo) {
    if (bo != nullptr) disown(*bo);
}

Bo::~Bo() { gpu_.release(*this); }

void Gpu::release(Bo& bo) {
    if (!bo.owned_) {
        return;
    }
    if (bo.counted_) {
        allocated_ -= bo.size_;
        bo.counted_ = false;
    }
    constexpr uint64_t kMaxPoolBytes = 128ull << 20;
    constexpr uint64_t kMaxPoolEntry = 16ull << 20;
    constexpr size_t kMaxPoolCount = 256;
    if (poolEnabled_ && bo.poolable_ && bo.size_ <= kMaxPoolEntry) {
        std::vector<PooledBo> evict;
        {
            std::lock_guard<std::mutex> g(poolLock_);
            if (!closing_) {
                pool_.push_back(PooledBo{bo.handle_, bo.flags_, bo.size_, bo.iova_, bo.cpu_});
                poolBytes_ += bo.size_;
                bo.owned_ = false;
                while ((poolBytes_ > kMaxPoolBytes || pool_.size() > kMaxPoolCount) && !pool_.empty()) {
                    evict.push_back(pool_.front());
                    poolBytes_ -= pool_.front().size;
                    pool_.erase(pool_.begin());
                }
            }
        }
        for (const PooledBo& e : evict) {
            if (e.cpu != nullptr) t_->unmap(e.handle, e.cpu);
            DrmGemClose c{e.handle, 0};
            t_->call(kGemClose, &c, sizeof(c));
        }
        if (!bo.owned_) return;
    }
    if (bo.cpu_ != nullptr) {
        t_->unmap(bo.handle_, bo.cpu_);
    }
    DrmGemClose c{bo.handle_, 0};
    t_->call(kGemClose, &c, sizeof(c));
}

Gpu::~Gpu() {
    {
        std::unique_lock<std::mutex> g(queuesLock_);
        queuesGone_.wait(g, [this] { return queues_ == 0; });
    }
    forgetSurfaceBuffers(this);
    std::vector<PooledBo> drain;
    {
        std::lock_guard<std::mutex> g(poolLock_);
        closing_ = true;
        drain.swap(pool_);
        poolBytes_ = 0;
    }
    for (const PooledBo& e : drain) {
        if (e.cpu != nullptr) t_->unmap(e.handle, e.cpu);
        DrmGemClose c{e.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
    }
}

Gpu::QueueHold::QueueHold(Gpu& gpu) : gpu_(gpu) {
    std::lock_guard<std::mutex> g(gpu_.queuesLock_);
    gpu_.queues_++;
}

Gpu::QueueHold::~QueueHold() {
    // (told under the lock: once it is let go the Gpu may be destroyed, and nothing of it is touched after)
    std::lock_guard<std::mutex> g(gpu_.queuesLock_);
    if (--gpu_.queues_ == 0) gpu_.queuesGone_.notify_all();
}

int Gpu::newQueue(uint32_t priority, uint32_t* id) {
    MsmSubmitQueue q{0, priority, 0};
    int e = t_->call(kSubmitQueueNew, &q, sizeof(q));
    if (e == 0) {
        *id = q.id;
    }
    return e;
}

void Gpu::closeQueue(uint32_t id) {
    if (id != 0) {
        uint32_t q = id;
        t_->call(kSubmitQueueClose, &q, sizeof(q));
    }
}

int Gpu::submit(uint32_t queue, const Bo& commands, uint32_t offsetBytes, uint32_t words, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    return submit(queue, commands, std::vector<std::pair<uint32_t, uint32_t>>{{offsetBytes, words}}, uses, fence);
}

// metal_pm4=N dumps the first N submitted command buffers, metal_pm4_words=M caps the words per run (default 512),
// metal_targets=1 reports each IOSurface a pass draws into. The host tests reach them with HAKIOS_METAL_* instead of a
// boot-arg. A draw is a few hundred packets, so the cap is what keeps a boot's log finite: the first submissions after
// launch are the ones whose artefacts are seen.
unsigned bootArgNumber(const char* name, unsigned fallback) {
    static const char* args = [] {
#if defined(__APPLE__)
        static char buffer[2048];
        size_t size = sizeof buffer;
        if (sysctlbyname("kern.bootargs", buffer, &size, nullptr, 0) != 0) {
            return static_cast<const char*>(nullptr);
        }
        return static_cast<const char*>(buffer);
#else
        return static_cast<const char*>(nullptr);
#endif
    }();
    if (args != nullptr) {
        const size_t n = std::strlen(name);
        for (const char* at = std::strstr(args, name); at != nullptr; at = std::strstr(at + 1, name)) {
            if (at[n] == '=') {
                return unsigned(std::strtoul(at + n + 1, nullptr, 0));
            }
        }
    }
    if (const char* e = std::getenv(name)) {
        return unsigned(std::strtoul(e, nullptr, 0));
    }
    return fallback;
}

namespace {

void dumpPm4(const Bo& commands, const std::vector<std::pair<uint32_t, uint32_t>>& runs) {
    static const unsigned limit = bootArgNumber("metal_pm4", 0);
    static const unsigned cap = bootArgNumber("metal_pm4_words", 512);
    static unsigned dumped;

    if (limit == 0 || dumped >= limit) {
        return;
    }
    dumped++;
    const uint32_t* words = static_cast<const uint32_t*>(commands.cpu());
    if (words == nullptr || commands.size() < 4) {
        return;
    }
    std::fprintf(stderr, "HakiosMetal: pm4 dump %u/%u: %zu run(s), %llu bytes at %#llx\n", dumped, limit, runs.size(),
                 (unsigned long long)commands.size(), (unsigned long long)commands.gpuAddress());
    for (size_t i = 0; i < runs.size(); i++) {
        const uint32_t bytes = runs[i].first;
        const uint32_t total = runs[i].second;
        const uint32_t shown = total < cap ? total : cap;
        std::fprintf(stderr, "HakiosMetal: pm4 run %zu: %u words at +%u\n", i, total, bytes);
        for (uint32_t k = 0; k < shown; k += 8) {
            std::fprintf(stderr, "HakiosMetal: pm4 %04x:", bytes / 4 + k);
            for (uint32_t j = k; j < k + 8 && j < shown; j++) {
                std::fprintf(stderr, " %08x", words[bytes / 4 + j]);
            }
            std::fprintf(stderr, "\n");
        }
        if (total > shown) {
            std::fprintf(stderr, "HakiosMetal: pm4 run %zu: %u more words not dumped (metal_pm4_words)\n", i,
                         total - shown);
        }
    }
}
}  // namespace

int Gpu::submit(uint32_t queue, const Bo& commands, const std::vector<std::pair<uint32_t, uint32_t>>& runs, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    // (each run is a CP_INDIRECT_BUFFER of its own in the kernel's ring, whose IB_SIZE holds 20 bits: a longer one would
    // run cut short, so it is refused here, as is a count the kernel would refuse)
    if (runs.empty() || runs.size() > kMaxSubmitCmds) {
        return EINVAL;
    }
    for (const auto& [offsetBytes, words] : runs) {
        if (words == 0 || words > pm4::kMaxIbWords || offsetBytes % 4 != 0 || offsetBytes + 4ull * words > commands.size()) {
            return EINVAL;
        }
    }
    dumpPm4(commands, runs);

    // the command buffer is the first of the buffers; the others follow it once each, read or written
    std::vector<MsmSubmitBo> bos;
    bos.reserve(uses.size() + 1);
    bos.push_back(MsmSubmitBo{kSubmitBoRead, commands.handle(), commands.gpuAddress()});
    for (const BoUse& u : uses) {
        if (u.bo == &commands) {
            continue;
        }
        bool seen = false;
        for (MsmSubmitBo& b : bos) {
            if (b.handle == u.bo->handle()) {
                b.flags |= u.write ? kSubmitBoWrite : kSubmitBoRead;
                seen = true;
                break;
            }
        }
        if (!seen) {
            bos.push_back(MsmSubmitBo{u.write ? kSubmitBoWrite : kSubmitBoRead, u.bo->handle(), u.bo->gpuAddress()});
        }
    }
    std::vector<MsmSubmitCmd> cmds(runs.size());
    for (size_t i = 0; i < runs.size(); i++) {
        cmds[i].type = kSubmitCmdBuf;
        cmds[i].submit_idx = 0;
        cmds[i].submit_offset = runs[i].first;
        cmds[i].size = runs[i].second * 4;
    }
    MsmGemSubmit s{};
    s.flags = kPipe3D;
    s.nr_bos = uint32_t(bos.size());
    s.nr_cmds = uint32_t(cmds.size());
    s.bos = uint64_t(uintptr_t(bos.data()));
    s.cmds = uint64_t(uintptr_t(cmds.data()));
    s.fence_fd = -1;
    s.queueid = queue;
    int e = t_->call(kGemSubmit, &s, sizeof(s));
    if (e == 0) {
        *fence = s.fence;
    }
    return e;
}

int Gpu::wait(uint32_t queue, uint32_t fence, int64_t timeoutNs) {
    MsmWaitFence w{};
    w.fence = fence;
    w.timeout = deadline(*t_, timeoutNs);
    w.queueid = queue;
    return t_->call(kWaitFence, &w, sizeof(w));
}

int Gpu::cpuPrep(const Bo& bo, uint32_t op, int64_t timeoutNs) {
    MsmGemCpuPrep p{bo.handle(), op, deadline(*t_, timeoutNs)};
    return t_->call(kGemCpuPrep, &p, sizeof(p));
}

void Gpu::cpuFini(const Bo& bo) {
    MsmGemCpuFini f{bo.handle()};
    t_->call(kGemCpuFini, &f, sizeof(f));
}

}  // namespace hakios::metal
