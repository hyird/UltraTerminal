#include <array>
#include <atomic>
#include <cassert>
#include <stdexcept>
#include <vector>

#include "platform/windows/idd/idd_shared.protocol.h"
#include "platform/windows/idd_install.transport.h"
#include "platform/windows/idd_topology.transport.h"

using namespace ultraterimal::agent;

namespace {
void require(bool condition) {
    if (!condition) {
        throw std::runtime_error("IDD invariant failed");
    }
}
} // namespace

int main() {
    // 1. Adapter classification tests
    assert(isUltraterimalIddAdapter(L"Ultraterimal Virtual Display"));
    assert(isUltraterimalIddAdapter(L"ultraterimal virtual display (idd)"));
    assert(!isUltraterimalIddAdapter(L"NVIDIA GeForce RTX 4090"));

    assert(isSoftwareDisplayAdapter(L"Red Hat VirtIO GPU DOD controller", 0x1AF4));
    assert(isSoftwareDisplayAdapter(L"Microsoft Basic Display Adapter", 0x1414));
    assert(isSoftwareDisplayAdapter(L"Microsoft Hyper-V Video", 0));
    assert(isSoftwareDisplayAdapter(L"Red Hat QXL controller", 0x1B36));
    assert(isSoftwareDisplayAdapter(L"VMware SVGA 3D", 0x15AD));
    assert(isSoftwareDisplayAdapter(L"SiliconMotion WDDM Display Driver", 0x19E5));
    assert(isSoftwareDisplayAdapter(L"SiliconMotion WDDM Display Driver", 0));
    assert(isSoftwareDisplayAdapter(L"ASPEED Graphics Family(WDDM)", 0x1A03));
    assert(isSoftwareDisplayAdapter(L"Matrox G200eW3 (Nuvoton) WDDM 2.0", 0x102B));
    assert(isSoftwareDisplayAdapter(L"Generic Server BMC", 0x126F));
    assert(!isSoftwareDisplayAdapter(L"Ultraterimal Virtual Display", 0));
    assert(!isSoftwareDisplayAdapter(L"NVIDIA GeForce RTX 4090", 0x10DE));
    assert(!isSoftwareDisplayAdapter(L"AMD Radeon RX 7900 XTX", 0x1002));
    assert(!isSoftwareDisplayAdapter(L"Intel(R) UHD Graphics 770", 0x8086));

    // Real outputs win, including hot-plug during takeover. One-shot tools
    // share an active IDD but leave an existing software console alone.
    for (const bool preferIdd : {false, true}) {
        require(ActiveDisplays{}.needsIdd(preferIdd));
        require(ActiveDisplays{.idd = true}.needsIdd(preferIdd));
        require(!ActiveDisplays{.hardware = true}.needsIdd(preferIdd));
        require(!ActiveDisplays{.hardware = true, .software = true, .idd = true}.needsIdd(preferIdd));
    }
    require(ActiveDisplays{.software = true}.needsIdd(true));
    require(!ActiveDisplays{.software = true}.needsIdd(false));

    // Windows build support check (Win10 1903 / Server 2022+ build 18362+ through Win11 / Server 2025)
    assert(!isSupportedIddWindowsVersion(6, 3));
    assert(!isSupportedIddWindowsVersion(10, 14393));
    assert(!isSupportedIddWindowsVersion(10, 16299));
    assert(!isSupportedIddWindowsVersion(10, 17134));
    assert(!isSupportedIddWindowsVersion(10, 17763));
    assert(isSupportedIddWindowsVersion(10, 18362));
    assert(isSupportedIddWindowsVersion(10, 19041));
    assert(isSupportedIddWindowsVersion(10, 20348));
    assert(isSupportedIddWindowsVersion(10, 26100));
    assert(isSupportedIddWindowsVersion(11, 0));

    // 2. Dirty band computation tests
    {
        const auto empty = idd::computeDirtyBand(1920, 1080, {});
        assert(empty.fullFrame);
        assert(empty.rowBegin == 0 && empty.rowEnd == 1080);
        assert(empty.changedPixels == 1920ull * 1080ull);
    }
    {
        const std::array<idd::DirtyRect, 2> rects{{{10, 101, 210, 201}, {300, 150, 500, 305}}};
        const auto band = idd::computeDirtyBand(1920, 1080, rects);
        assert(!band.fullFrame);
        assert(band.rowBegin == 100);
        assert(band.rowEnd == 306);
        assert(band.changedPixels == 200ull * 100ull + 200ull * 155ull);
    }
    {
        // Area > 60% of frame triggers full-frame mode.
        const std::array<idd::DirtyRect, 1> huge{{{0, 0, 1920, 800}}};
        const auto band = idd::computeDirtyBand(1920, 1080, huge);
        assert(band.fullFrame);
        assert(band.rowBegin == 0 && band.rowEnd == 1080);
    }
    {
        // Out-of-bounds clamping
        const std::array<idd::DirtyRect, 1> oob{{{-50, -10, 100, 99}}};
        const auto band = idd::computeDirtyBand(1920, 1080, oob);
        assert(!band.fullFrame);
        assert(band.rowBegin == 0 && band.rowEnd == 100);
        assert(band.changedPixels == 100ull * 99ull);
    }
    {
        // Too many rects (>64) falls back to full frame.
        std::vector<idd::DirtyRect> many(65, {0, 0, 10, 10});
        const auto band = idd::computeDirtyBand(1920, 1080, many);
        assert(band.fullFrame);
    }
    // 3. Custom mode validation tests
    assert(idd::isValidCustomMode(1920, 1080));
    assert(idd::isValidCustomMode(1512, 982));
    assert(idd::isValidCustomMode(640, 480));
    assert(idd::isValidCustomMode(3840, 2160));
    assert(!idd::isValidCustomMode(638, 480));
    assert(!idd::isValidCustomMode(1921, 1080));
    assert(!idd::isValidCustomMode(1920, 1081));
    assert(!idd::isValidCustomMode(4096, 2160));

    // 4. INF DriverVer parsing tests
    {
        constexpr std::string_view kInf =
            "[Version]\r\n"
            "Signature=\"$Windows NT$\"\r\n"
            "DriverVer=11/28/2026,1.0.68.0\r\n";
        const auto ver = parseInfDriverVersion(kInf);
        assert(ver.has_value() && *ver == L"1.0.68.0");
    }
    {
        constexpr std::string_view kBomAndComments =
            "\xEF\xBB\xBF; header comment\n"
            "[Other]\n"
            "DriverVer = 01/01/2020, 9.9.9.9\n"
            "[ version ]\n"
            "  driverver = 11/28/2026 , 1.2.34.56 ; inline comment\n";
        const auto ver = parseInfDriverVersion(kBomAndComments);
        assert(ver.has_value() && *ver == L"1.2.34.56");
    }
    assert(!parseInfDriverVersion("[Version]\nDriverVer=11/28/2026\n").has_value());
    assert(!parseInfDriverVersion("[Version]\nDriverVer=11/28/2026,1..0\n").has_value());
    assert(!parseInfDriverVersion("[Version]\nDriverVer=11/28/2026,invalid\n").has_value());
    assert(!parseInfDriverVersion("[Strings]\nDriverVer=11/28/2026,1.0.0.0\n").has_value());

    // 5. Shared-memory version, triple-slot count, and seqlock snapshot invariants
    static_assert(idd::kShmVersion == 5u);
    static_assert(idd::kSlotCount == 3u);
    require(idd::kSlotCount == 3u);
    {
        std::array<idd::SlotMetadata, idd::kSlotCount> slots{};
        auto& slot = slots[2];
        slot.writeSeq.store(1u, std::memory_order_release);
        slot.frameSeq = 42u;
        slot.width = 1920u;
        slot.height = 1080u;
        slot.pitch = 1920u * 4u;
        slot.format = idd::kFormatBgra8;
        slot.qpcTicks = 987654u;
        slot.dirtyRowBegin = 10u;
        slot.dirtyRowEnd = 20u;
        slot.fullFrame = 0u;
        slot.changedPixels = 19200u;
        slot.writeSeq.store(2u, std::memory_order_release);

        const auto seq1 = slot.writeSeq.load(std::memory_order_acquire);
        const auto snap = slot.snapshot();
        const auto seq2 = slot.writeSeq.load(std::memory_order_acquire);
        require((seq1 & 1u) == 0u && seq1 == 2u && seq1 == seq2);
        require(snap.frameSeq == 42u && snap.width == 1920u && snap.height == 1080u);
        require(snap.pitch == 1920u * 4u && snap.format == idd::kFormatBgra8);
        require(snap.qpcTicks == 987654u && snap.dirtyRowBegin == 10u && snap.dirtyRowEnd == 20u);
        require(snap.fullFrame == 0u && snap.changedPixels == 19200u);
    }

    // 6. Unpainted transition frame detector tests
    {
        const auto makeFrame = [](std::uint32_t w, std::uint32_t h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
            std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * h * 4u, 0u);
            for (std::size_t i = 0; i < buf.size(); i += 4u) {
                buf[i] = b;
                buf[i + 1u] = g;
                buf[i + 2u] = r;
                buf[i + 3u] = 255u;
            }
            return buf;
        };
        const auto fillRect = [](std::vector<std::uint8_t>& buf, std::uint32_t w,
                                 std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1,
                                 std::uint8_t b, std::uint8_t g, std::uint8_t r) {
            for (std::uint32_t y = y0; y < y1; ++y) {
                for (std::uint32_t x = x0; x < x1; ++x) {
                    const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
                    buf[off] = b;
                    buf[off + 1u] = g;
                    buf[off + 2u] = r;
                    buf[off + 3u] = 255u;
                }
            }
        };
        constexpr std::uint32_t W = 200u, H = 200u, P = W * 4u;
        // Normal non-black desktop frame -> false
        {
            const auto frame = makeFrame(W, H, 120u, 80u, 40u);
            require(!idd::isLikelyUnpaintedTransitionFrame(frame, W, H, P));
        }
        // All-black (0,0,0) init frame -> true
        {
            const auto frame = makeFrame(W, H, 0u, 0u, 0u);
            require(idd::isLikelyUnpaintedTransitionFrame(frame, W, H, P));
        }
        // Pure-black interior with non-black bottom taskbar strip -> true
        {
            auto frame = makeFrame(W, H, 0u, 0u, 0u);
            fillRect(frame, W, 0u, H - 24u, W, H, 32u, 48u, 64u);
            require(idd::isLikelyUnpaintedTransitionFrame(frame, W, H, P));
        }
        // Non-black top-left interior with pure-black right AND bottom borders -> true
        {
            auto frame = makeFrame(W, H, 0u, 0u, 0u);
            fillRect(frame, W, 0u, 0u, 160u, 160u, 100u, 150u, 200u);
            require(idd::isLikelyUnpaintedTransitionFrame(frame, W, H, P));
        }
        // Non-black interior with only dark-gray (#1e1e1e) borders -> false
        {
            auto frame = makeFrame(W, H, 0x1eu, 0x1eu, 0x1eu);
            fillRect(frame, W, 0u, 0u, 160u, 160u, 100u, 150u, 200u);
            require(!idd::isLikelyUnpaintedTransitionFrame(frame, W, H, P));
        }
        // Non-black interior with black right edge only (non-black bottom taskbar) -> false
        {
            auto frame = makeFrame(W, H, 100u, 150u, 200u);
            fillRect(frame, W, W - 20u, 0u, W, H - 24u, 0u, 0u, 0u);
            require(!idd::isLikelyUnpaintedTransitionFrame(frame, W, H, P));
        }
        // Small/invalid dimensions or undersized buffer -> false
        {
            const auto small = makeFrame(32u, 32u, 0u, 0u, 0u);
            require(!idd::isLikelyUnpaintedTransitionFrame(small, 32u, 32u, 32u * 4u));
            const auto tiny = std::vector<std::uint8_t>(100u, 0u);
            require(!idd::isLikelyUnpaintedTransitionFrame(tiny, W, H, P));
            require(!idd::isLikelyUnpaintedTransitionFrame(makeFrame(W, H, 0u, 0u, 0u), W, H, P - 4u));
        }
    }
    return 0;
}
