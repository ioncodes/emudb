#include "worker_driver.hpp"

#include "file_io.hpp"
#include "game_id.hpp"
#include "input_sequence.hpp"
#include "png_writer.hpp"

#include <ymir/hw/smpc/peripheral/peripheral_report.hpp>
#include <ymir/hw/smpc/peripheral/peripheral_state_common.hpp>
#include <ymir/media/loader/loader.hpp>
#include <ymir/sys/backup_ram.hpp>
#include <ymir/sys/memory_defs.hpp>
#include <ymir/sys/saturn.hpp>
#include <ymir/util/date_time.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace yscreen {

namespace {

    struct FrameBuffer {
        std::vector<std::uint32_t> pixels;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        bool fresh = false;
    };

    struct DriverState {
        FrameBuffer fb;
        ymir::peripheral::Button report_buttons = ymir::peripheral::Button::All;
    };

    void on_frame_complete(std::uint32_t* fb, std::uint32_t w, std::uint32_t h, void* ctx) {
        if (w == 0 || h == 0)
            return;

        auto* state = static_cast<DriverState*>(ctx);
        state->fb.pixels.assign(fb, fb + static_cast<size_t>(w) * h);
        state->fb.width = w;
        state->fb.height = h;
        state->fb.fresh = true;
    }

    void on_peripheral_report(ymir::peripheral::PeripheralReport& report, void* ctx) {
        auto* state = static_cast<DriverState*>(ctx);

        report.type = ymir::peripheral::PeripheralType::ControlPad;
        report.report.controlPad.buttons = state->report_buttons;
    }

    void install_smpc_bypass(ymir::Saturn& saturn) {
        ymir::smpc::PersistentSMPCData smpcData{};
        smpcData.STE = true;
        saturn.SMPC.LoadPersistentData(smpcData);
    }

    bool is_unicolor(const std::vector<std::uint32_t>& pixels) {
        if (pixels.empty())
            return true;

        const std::uint32_t first = pixels.front();
        for (auto px : pixels) {
            if (px != first)
                return false;
        }
        return true;
    }

}

WorkerResult run_worker(const WorkerOptions& opts) {
    WorkerResult result;

    std::vector<std::uint8_t> ipl;
    if (!read_file(opts.ipl_path, ipl)) {
        result.error = fmt::format("failed to read IPL '{}'", opts.ipl_path.string());
        return result;
    }
    if (ipl.size() != ymir::sys::kIPLSize) {
        result.error = fmt::format("IPL size mismatch: got {} bytes, expected {}", ipl.size(), ymir::sys::kIPLSize);
        return result;
    }

    ymir::media::Disc disc;
    auto noop_msg = [](ymir::media::MessageType, std::string) {};
    if (!ymir::media::LoadDisc(opts.disc_path, disc, true, noop_msg)) {
        result.error = fmt::format("failed to load disc '{}'", opts.disc_path.string());
        return result;
    }
    if (disc.header.hwID != ymir::media::SaturnHeader::kExpectedHwId) {
        result.error = "disc header is invalid (not a Saturn disc?)";
        return result;
    }

    result.game_id = normalize_game_id(disc.header.productNumber);
    result.game_title = disc.header.gameTitle;
    if (result.game_id.empty()) {
        result.error = "disc has empty product number; cannot derive game_id";
        return result;
    }

    auto saturn = std::make_unique<ymir::Saturn>();
    DriverState state;

    saturn->configuration.rtc.mode = ymir::core::config::rtc::Mode::Virtual;
    saturn->configuration.rtc.virtHardResetStrategy =
        ymir::core::config::rtc::HardResetStrategy::ResetToFixedTime;
    saturn->configuration.rtc.virtHardResetTimestamp = util::datetime::to_timestamp(
        util::datetime::DateTime{.year = 1994, .month = 1, .day = 1, .hour = 0, .minute = 0, .second = 0});

    saturn->LoadIPL(std::span<std::uint8_t, ymir::sys::kIPLSize>{ipl.data(), ymir::sys::kIPLSize});

    auto& port1 = saturn->SMPC.GetPeripheralPort1();
    port1.SetPeripheralReportCallback({&state, &on_peripheral_report});
    port1.ConnectControlPad();

    saturn->VDP.UseSoftwareRenderer();
    saturn->VDP.SetSoftwareRenderCallback({&state, &on_frame_complete});

    ymir::bup::BackupMemory bup;
    bup.CreateInMemory(ymir::sys::kInternalBackupRAMSize);
    saturn->mem.SetInternalBackupRAM(std::move(bup));

    install_smpc_bypass(*saturn);

    saturn->Reset(true);
    saturn->LoadDisc(std::move(disc));

    // Watchdog. RunFrame() can hang inside the core (e.g. NBA Jam TE (J)
    // T-8102G never returns from it after ~1450 frames), so a deadline check
    // in the main loop isn't enough: a separate thread watches progress and,
    // on stall/overrun, reports what was captured and terminates the process
    // with exit 0 so the frames already on disk are kept.
    using Clock = std::chrono::steady_clock;
    const auto run_start = Clock::now();
    std::atomic<std::int64_t> last_progress_ns{run_start.time_since_epoch().count()};
    std::atomic<int> frames_written{0};
    std::atomic<int> frames_run{0};
    std::mutex png_mutex; // held while a PNG is being written, so we never exit mid-write
    std::mutex wd_mutex;
    std::condition_variable wd_cv;
    bool wd_done = false;

    std::thread watchdog([&] {
        std::unique_lock lk{wd_mutex};
        while (!wd_done) {
            wd_cv.wait_for(lk, std::chrono::seconds(1));
            if (wd_done)
                break;
            const auto now = Clock::now();
            const auto since_start = std::chrono::duration_cast<std::chrono::seconds>(now - run_start).count();
            const auto since_progress = std::chrono::duration_cast<std::chrono::seconds>(
                                            now.time_since_epoch() - Clock::duration{last_progress_ns.load()})
                                            .count();
            const char* reason = nullptr;
            if (opts.stall_seconds > 0 && since_progress >= opts.stall_seconds)
                reason = "stalled";
            else if (opts.max_seconds > 0 && since_start >= opts.max_seconds)
                reason = "overran";
            if (!reason)
                continue;

            std::lock_guard png_lk{png_mutex};
            fmt::print(stderr,
                       "[worker] watchdog: emulation {} (frame {}, {}s since last frame, {}s total); "
                       "keeping {} frame(s) already written\n",
                       reason, frames_run.load(), since_progress, since_start, frames_written.load());
            fmt::print(stderr, "[worker] game_id={} title=\"{}\" frames={}\n", result.game_id, result.game_title,
                       frames_written.load());
            std::fflush(stderr);
            std::fflush(stdout);
            // The main thread is stuck inside the core; we can't unwind it.
            std::_Exit(0);
        }
    });
    struct WatchdogStop {
        std::mutex& m;
        std::condition_variable& cv;
        bool& done;
        std::thread& t;
        ~WatchdogStop() {
            {
                std::lock_guard lk{m};
                done = true;
            }
            cv.notify_all();
            t.join();
        }
    } watchdog_stop{wd_mutex, wd_cv, wd_done, watchdog};

    const int framerate = (saturn->GetVideoStandard() == ymir::core::config::sys::VideoStandard::PAL) ? 50 : 60;
    const int frames_per_iter = std::max(1, static_cast<int>(framerate * opts.seconds_per_iteration));

    int cumulative_frame = 0;

    for (int iter = 0; iter < opts.iterations; ++iter) {
        state.report_buttons = (cumulative_frame >= opts.input_start_frame)
                                   ? deterministic_buttons(iter)
                                   : ymir::peripheral::Button::All;

        for (int f = 0; f < frames_per_iter; ++f) {
            saturn->RunFrame();
            ++cumulative_frame;
            frames_run.store(cumulative_frame);
            last_progress_ns.store(Clock::now().time_since_epoch().count());
        }

        const bool capture_this_iter =
            opts.screenshot_every_n_iters > 0 && (iter + 1) % opts.screenshot_every_n_iters == 0;

        if (!capture_this_iter || !state.fb.fresh)
            continue;
        state.fb.fresh = false;

        if (is_unicolor(state.fb.pixels))
            continue;

        const auto path = opts.out_dir / fmt::format("{}.png", cumulative_frame);
        std::lock_guard png_lk{png_mutex};
        if (write_png(path, state.fb.pixels.data(), state.fb.width, state.fb.height)) {
            ++result.frames_written;
            frames_written.store(result.frames_written);
        } else {
            fmt::print(stderr, "[{}] failed to write {}\n", result.game_id, path.string());
        }
    }

    result.ok = true;
    return result;
}

}
