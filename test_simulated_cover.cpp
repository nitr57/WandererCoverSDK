/* *******************************************************************************
 * MIT License
 *
 * Copyright (c) 2026 Nico Trost
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 * **************************************************************************** */

/* Automatic tests of the SDK against a simulated cover on a pseudo terminal.
 * Usage: test_simulated_cover <scenario>, see main() */

#include "WandererCoverSDK.h"
#include "WandererCoverDevice.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <libudev.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <termios.h>
#include <unistd.h>

using Clock = std::chrono::steady_clock;

static int g_failures = 0;

#define CHECK(condition)                                                  \
    do                                                                    \
    {                                                                     \
        if (!(condition))                                                 \
        {                                                                 \
            printf("[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            g_failures++;                                                 \
        }                                                                 \
    } while (0)

/* Exit code of a scenario that can't be tested at the moment */
static const int kSkipped = 77;

/* The SDK watches a busy port with inotify. A user has few instances of it,
 * often 128 for all programs, so this replaces the C library's function: it
 * hands out instances reserved before, or none at all. */
static std::atomic<bool> g_noInotify{false};
static std::mutex g_inotifyMutex;
static std::vector<int> g_reservedInotify;

extern "C" int inotify_init1(int flags) noexcept
{
    if (g_noInotify)
    {
        errno = EMFILE;
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_inotifyMutex);
    if (!g_reservedInotify.empty())
    {
        int fd = g_reservedInotify.back();
        g_reservedInotify.pop_back();
        return fd;
    }
    return (int)syscall(SYS_inotify_init1, flags);
}

static void ReserveInotify(int count)
{
    for (int i = 0; i < count; i++)
    {
        int fd = (int)syscall(SYS_inotify_init1, IN_NONBLOCK | IN_CLOEXEC);
        if (fd < 0)
        {
            printf("Skipped: no inotify instance free\n");
            exit(kSkipped);
        }
        g_reservedInotify.push_back(fd);
    }
}

static void SleepMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

/* Replaces libudev, so that a scan sees the simulated covers only and never
 * touches real devices */
/* A non-CH340 device plugged into a socket that used to hold a cover. */
static dev_t g_otherDevice = 0;
static std::mutex g_portsMutex;
static std::vector<std::string> g_ports;       /* Device nodes of the plugged in CH340 devices */
static std::atomic<int> g_enumerationMs{0};    /* A scan goes on this long after it has listed the ports */

static void PlugIn(const std::vector<std::string> &ports)
{
    std::lock_guard<std::mutex> lock(g_portsMutex);
    g_ports = ports;
}

struct udev_list_entry
{
    std::string name;
    udev_list_entry *next;
};
struct udev_enumerate
{
    std::vector<udev_list_entry> entries;
};
struct udev_device
{
    std::string node;
};

extern "C"
{
    struct udev *udev_new() { return reinterpret_cast<struct udev *>(&g_ports); }
    struct udev *udev_unref(struct udev *) { return nullptr; }
    struct udev_enumerate *udev_enumerate_new(struct udev *) { return new udev_enumerate; }
    struct udev_enumerate *udev_enumerate_unref(struct udev_enumerate *enumerate)
    {
        delete enumerate;
        return nullptr;
    }
    int udev_enumerate_add_match_subsystem(struct udev_enumerate *, const char *) { return 0; }
    int udev_enumerate_scan_devices(struct udev_enumerate *enumerate)
    {
        {
            std::lock_guard<std::mutex> lock(g_portsMutex);
            for (const auto &port : g_ports)
            {
                enumerate->entries.push_back({port, nullptr});
            }
        }
        for (size_t i = 1; i < enumerate->entries.size(); i++)
        {
            enumerate->entries[i - 1].next = &enumerate->entries[i];
        }
        SleepMs(g_enumerationMs);
        return 0;
    }
    struct udev_list_entry *udev_enumerate_get_list_entry(struct udev_enumerate *enumerate)
    {
        return enumerate->entries.empty() ? nullptr : &enumerate->entries[0];
    }
    struct udev_list_entry *udev_list_entry_get_next(struct udev_list_entry *entry) { return entry->next; }
    const char *udev_list_entry_get_name(struct udev_list_entry *entry) { return entry->name.c_str(); }
    struct udev_device *udev_device_new_from_devnum(struct udev *, char, dev_t number)
    {
        return new udev_device{number == g_otherDevice ? "other" : "cover"};
    }
    struct udev_device *udev_device_new_from_syspath(struct udev *, const char *path) { return new udev_device{path}; }
    struct udev_device *udev_device_new_from_subsystem_sysname(struct udev *, const char *, const char *) { return nullptr; }
    struct udev_device *udev_device_unref(struct udev_device *device)
    {
        delete device;
        return nullptr;
    }
    struct udev_device *udev_device_get_parent_with_subsystem_devtype(struct udev_device *device, const char *, const char *)
    {
        return device;
    }
    const char *udev_device_get_sysattr_value(struct udev_device *device, const char *name)
    {
        if (device->node == "other")
            return "0403";
        return strcmp(name, "idVendor") == 0 ? "1a86" : "7523";
    }
    const char *udev_device_get_devnode(struct udev_device *device) { return device->node.c_str(); }
    struct udev_list_entry *udev_device_get_devlinks_list_entry(struct udev_device *) { return nullptr; }
}

/* Behaves like the cover's firmware as far as it is known: broadcasts its
 * status while it stands still, and neither sends nor reads while it moves. */
class SimulatedCover
{
public:
    /* Set these before the command they are meant for */
    std::atomic<int> bytesReceived{0}; /* Includes the empty wake-up command */
    std::atomic<int> startDelayMs{0};   /* Keeps broadcasting the old position this long after a move command */
    std::atomic<int> moveMs{1000};      /* Duration of a move */
    std::atomic<float> stopAt{-1.0f};   /* Stop a move at this angle instead of the target */
    std::atomic<float> settleOffset{0}; /* The position is this far off for settleMs after a move */
    std::atomic<int> settleMs{0};
    std::atomic<bool> powered{true};
    std::atomic<bool> garbled{false};   /* A wrong character in the name in every status line */
    std::atomic<float> jitter{0};       /* The position is alternately this far below and above */
    std::atomic<float> misread{0};      /* Every other status line has this position, unless 0 */
    std::atomic<int> commandMs{0};      /* Looks for a command only this often */

    /* format: the status line, with %.2f for the current position. Without it
     * the usual one, with the set angles. */
    explicit SimulatedCover(const char *format = nullptr, float position = 20.0f,
                            float closeAngle = 20.0f, float openAngle = 150.0f)
        : m_format(format), m_position(position), m_closeAngle(closeAngle), m_openAngle(openAngle)
    {
        m_master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (m_master < 0 || grantpt(m_master) != 0 || unlockpt(m_master) != 0)
        {
            perror("pseudo terminal");
            exit(2);
        }
        m_name = ptsname(m_master);

        /* Kept open so the terminal survives the SDK closing its side */
        m_slave = open(m_name.c_str(), O_RDWR | O_NOCTTY);
        struct termios tio;
        if (m_slave < 0 || tcgetattr(m_slave, &tio) != 0)
        {
            perror("pseudo terminal");
            exit(2);
        }
        cfmakeraw(&tio);
        tcsetattr(m_slave, TCSANOW, &tio);

        m_thread = std::thread([this] { Run(); });
    }

    ~SimulatedCover()
    {
        m_run = false;
        m_thread.join();
        close(m_slave);
        close(m_master);
        /* The SDK's in-use marker for this port, see README */
        unlink(MarkerPath().c_str());
    }

    /* Register with the SDK, as WCCoverScan would. Returns the id. */
    int Register() { return Register(m_name); }

    static int Register(const std::string &portName)
    {
        auto device = std::make_shared<WandererCover::Device>();
        device->port = std::make_shared<WandererCover::SerialPort>();
        device->portName = portName;
        std::lock_guard<std::mutex> lock(WandererCover::g_globalMutex);
        int id = (int)WandererCover::g_devices.size();
        WandererCover::g_devices[id] = device;
        return id;
    }

    const std::string &PortName() const { return m_name; }

    std::string MarkerPath() const
    {
        return "/tmp/ch34x-" + m_name.substr(m_name.rfind('/') + 1) + ".lock";
    }

    /* The commands received since the last call, each followed by a space */
    std::string TakeCommands()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::string commands;
        commands.swap(m_commands);
        return commands;
    }

private:
    void Broadcast(float position)
    {
        char line[128];
        m_odd = !m_odd;
        position += m_odd ? jitter.load() : -jitter.load();
        if (m_odd && misread != 0)
        {
            position = misread;
        }
        int len = m_format ? snprintf(line, sizeof(line), m_format, position)
                           : snprintf(line, sizeof(line), "WandererCoverV4A20250404A%.2fA%.2fA%.2fA12.10A0A0A0A\r\n",
                                      m_closeAngle, m_openAngle, position);
        if (char *name = garbled ? strstr(line, "WandererC") : nullptr)
        {
            name[strlen("Wanderer")] = 'G';
        }
        if (write(m_master, line, len) != len)
        {
            /* Nobody reads the port at the moment */
        }
    }

    /* Read up to the end of the next command. False if there is none yet. */
    bool ReadCommand(std::string &command)
    {
        char c;
        while (read(m_master, &c, 1) == 1)
        {
            bytesReceived++;
            if (c != '\n')
            {
                m_input += c;
            }
            else if (!m_input.empty())
            {
                command.swap(m_input);
                m_input.clear();
                return true;
            }
        }
        return false;
    }

    void Run()
    {
        enum { STANDING, STARTING, MOVING } state = STANDING;
        Clock::time_point stateSince = Clock::now(), lastBroadcast{}, arrived{}, lastLook{};
        float target = 0;

        while (m_run)
        {
            SleepMs(5);
            if (!powered)
            {
                continue;
            }

            auto now = Clock::now();
            auto inState = now - stateSince;

            if (state == MOVING)
            {
                if (inState < std::chrono::milliseconds(moveMs))
                {
                    continue;
                }
                m_position = stopAt >= 0 ? stopAt.load() : target;
                arrived = now;
                state = STANDING;
            }
            else if (state == STARTING && inState >= std::chrono::milliseconds(startDelayMs))
            {
                state = MOVING;
                stateSince = now;
                continue;
            }

            std::string command;
            bool look = state == STANDING && now - lastLook >= std::chrono::milliseconds(commandMs);
            if (look)
            {
                lastLook = now;
            }
            if (look && ReadCommand(command))
            {
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_commands += command + " ";
                }
                if (command == "1001" || command == "1000")
                {
                    target = command == "1001" ? m_openAngle : m_closeAngle;
                    if (target != m_position)
                    {
                        state = STARTING;
                        stateSince = now;
                    }
                }
                else if (int value = command.size() == 5 ? atoi(command.c_str()) : 0)
                {
                    (value >= 40000 ? m_openAngle : m_closeAngle) = (value - (value >= 40000 ? 40000 : 10000)) / 100.0f;
                }
            }

            if (now - lastBroadcast >= std::chrono::milliseconds(100))
            {
                bool settling = now - arrived < std::chrono::milliseconds(settleMs);
                Broadcast(m_position + (settling ? settleOffset.load() : 0.0f));
                lastBroadcast = now;
            }
        }
    }

    const char *m_format;
    float m_position, m_closeAngle, m_openAngle;
    bool m_odd = false;
    int m_master = -1, m_slave = -1;
    std::string m_name;
    std::string m_input;
    std::mutex m_mutex;
    std::string m_commands;
    std::atomic<bool> m_run{true};
    std::thread m_thread;
};

static int State(int id)
{
    WC_COVER_STATUS status;
    WC_ERROR_TYPE result = WCCoverGetStatus(id, &status);
    return result == WC_SUCCESS ? status.coverState : -(int)result;
}

/* Wait for the end of a move the way the README shows. Returns the final
 * state, or the negative error code; elapsedMs receives how long it took. */
static int WaitForMove(int id, int *elapsedMs = nullptr)
{
    auto start = Clock::now();
    int state;
    do
    {
        SleepMs(20);
        state = State(id);
    } while (state == WC_COVER_STATE_MOVING && Clock::now() - start < std::chrono::seconds(30));

    if (elapsedMs)
    {
        *elapsedMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    }
    return state;
}

static WC_ERROR_TYPE SetAngle(int id, unsigned int mask, float angle)
{
    WC_COVER_CONFIG config{};
    config.mask = mask;
    config.openPositionAngle = angle;
    config.closePositionAngle = angle;
    return WCCoverSetConfig(id, &config);
}

static WC_ERROR_TYPE SetBrightness(int id, int brightness)
{
    WC_COVER_CONFIG config{};
    config.mask = MASK_COVER_BRIGHTNESS;
    config.brightness = brightness;
    return WCCoverSetConfig(id, &config);
}

/* Status lines of the known firmware versions */
static void TestFormats()
{
    struct
    {
        const char *line, *model;
        int asiairControl;
    } formats[] = {
        {"WandererCoverV4A20250404A20.00A150.00A%.2fA12.10A7A100A1A\r\n", "V4", 1},
        {"WandererCoverV4A20250101A20.00A150.00A%.2fA12.10A7A100A\r\n", "V4", 0},
        {"WandererCoverV4ProA20250405A20.00A150.00A%.2fA12.10A7A100A1A\r\n", "V4Pro", 1},
    };
    for (const auto &format : formats)
    {
        SimulatedCover cover(format.line);
        int id = cover.Register();
        CHECK(WCCoverOpen(id) == WC_SUCCESS);
        WC_VERSION version{};
        CHECK(WCCoverGetVersion(id, &version) == WC_SUCCESS);
        CHECK(strcmp(version.model, format.model) == 0);
        WC_COVER_CONFIG config{};
        CHECK(WCCoverGetConfig(id, &config) == WC_SUCCESS);
        CHECK(config.brightness == 7);
        CHECK(config.heaterPower == 2);
        CHECK(config.asiairControl == format.asiairControl);
        CHECK(State(id) == WC_COVER_STATE_CLOSED);
        CHECK(WCCoverClose(id) == WC_SUCCESS);
    }
}

/* Every command arrives on its own, also when they follow each other at once */
static void TestCommands()
{
    SimulatedCover cover;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(SetBrightness(id, 100) == WC_SUCCESS);
    CHECK(SetBrightness(id, 0) == WC_SUCCESS);
    CHECK(SetAngle(id, MASK_COVER_OPEN_POSITION, 150.0f) == WC_SUCCESS);
    CHECK(SetAngle(id, MASK_COVER_CLOSE_POSITION, 20.0f) == WC_SUCCESS);
    CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
    CHECK(WCCoverCloseCover(id) == WC_SUCCESS);
    CHECK(WaitForMove(id) == WC_COVER_STATE_CLOSED);
    std::string commands = cover.TakeCommands();
    printf("received: %s\n", commands.c_str());
    CHECK(commands == "100 9999 55000 12000 1001 1000 ");
    WCCoverClose(id);
}

/* Status messages from before the move don't end it, however late they are */
static void TestLateStatus()
{
    SimulatedCover cover;
    cover.startDelayMs = 1000;
    cover.moveMs = 6000;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
    int elapsed;
    CHECK(WaitForMove(id, &elapsed) == WC_COVER_STATE_OPEN);
    printf("move ended after %d ms\n", elapsed);
    CHECK(elapsed > 6500 && elapsed < 8500);
    WCCoverClose(id);
}

/* The first status messages after a move can still be off the end */
static void TestSettling()
{
    SimulatedCover cover(nullptr, 150.0f);
    cover.settleOffset = 3.0f;
    cover.settleMs = 3000;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(WCCoverCloseCover(id) == WC_SUCCESS);
    CHECK(WaitForMove(id) == WC_COVER_STATE_CLOSED);
    WCCoverClose(id);
}

/* A cover that stops on the way is reported, just not at once */
static void TestStopsShort()
{
    SimulatedCover cover;
    cover.stopAt = 80.0f;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
    int elapsed;
    CHECK(WaitForMove(id, &elapsed) == WC_COVER_STATE_INTERMEDIATE);
    printf("stop reported after %d ms\n", elapsed);
    CHECK(elapsed > 5500 && elapsed < 8500);
    WCCoverClose(id);
}

/* Moving to where the cover already is ends at once */
static void TestAlreadyThere()
{
    SimulatedCover cover;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(WCCoverCloseCover(id) == WC_SUCCESS);
    int elapsed;
    CHECK(WaitForMove(id, &elapsed) == WC_COVER_STATE_CLOSED);
    CHECK(elapsed < 1000);
    WCCoverClose(id);
}

/* Closing right after opening: neither the old closed position from before the
 * first move nor the open one between the two ends the move */
static void TestReversed()
{
    SimulatedCover cover;
    cover.startDelayMs = 600;
    cover.moveMs = 2000;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
    CHECK(WCCoverCloseCover(id) == WC_SUCCESS);
    int elapsed;
    CHECK(WaitForMove(id, &elapsed) == WC_COVER_STATE_CLOSED);
    printf("move ended after %d ms\n", elapsed);
    CHECK(elapsed > 4500);
    CHECK(cover.TakeCommands() == "1001 1000 ");
    WCCoverClose(id);
}

/* The same with a cover that is quicker than the longest pause between two
 * status messages of a cover that stands still */
static void TestReversedShort()
{
    SimulatedCover cover;
    cover.startDelayMs = 900;
    cover.moveMs = 3600;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
    CHECK(WCCoverCloseCover(id) == WC_SUCCESS);
    int elapsed;
    CHECK(WaitForMove(id, &elapsed) == WC_COVER_STATE_CLOSED);
    printf("move ended after %d ms\n", elapsed);
    CHECK(elapsed > 8500);
    WCCoverClose(id);
}

/* No config command is sent into a running move */
static void TestConfigWhileMoving()
{
    SimulatedCover cover;
    cover.startDelayMs = 500;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
    SleepMs(400);
    CHECK(SetBrightness(id, 100) == WC_ERROR_INVALID_STATE);
    CHECK(WaitForMove(id) == WC_COVER_STATE_OPEN);
    CHECK(SetBrightness(id, 100) == WC_SUCCESS);
    SleepMs(200);
    CHECK(cover.TakeCommands() == "1001 100 ");
    WCCoverClose(id);
}

static void TestAngleLimits()
{
    SimulatedCover cover;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    for (float angle : {0.0f, 99.99f, 300.01f, 359.9f, -1.0f, NAN, INFINITY})
    {
        CHECK(SetAngle(id, MASK_COVER_OPEN_POSITION, angle) == WC_ERROR_INVALID_PARAMETER);
    }
    for (float angle : {0.0f, 9.99f, 90.01f, 299.0f, -1.0f, NAN, INFINITY})
    {
        CHECK(SetAngle(id, MASK_COVER_CLOSE_POSITION, angle) == WC_ERROR_INVALID_PARAMETER);
    }
    for (float angle : {100.0f, 300.0f})
    {
        CHECK(SetAngle(id, MASK_COVER_OPEN_POSITION, angle) == WC_SUCCESS);
    }
    for (float angle : {10.0f, 90.0f})
    {
        CHECK(SetAngle(id, MASK_COVER_CLOSE_POSITION, angle) == WC_SUCCESS);
    }
    SleepMs(200);
    CHECK(cover.TakeCommands() == "50000 70000 11000 19000 ");
    WCCoverClose(id);
}

/* A cover that stands still but sends nothing is an error until it is back */
static void TestPowerLoss()
{
    SimulatedCover cover;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    cover.powered = false;
    SleepMs(5500);
    CHECK(State(id) == -(int)WC_ERROR_COMMUNICATION);
    CHECK(WCCoverOpenCover(id) == WC_ERROR_COMMUNICATION);
    cover.powered = true;
    SleepMs(500);
    CHECK(State(id) == WC_COVER_STATE_CLOSED);
    WCCoverClose(id);
}

static int ElapsedMs(Clock::time_point start)
{
    return (int)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

/* A cover that loses its power on the way doesn't count as moving forever, also
 * if the command is repeated */
static void TestPowerLossMoving()
{
    SimulatedCover cover(nullptr, 90.0f, 90.0f, 100.0f);
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    cover.moveMs = 100000;
    CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
    auto start = Clock::now();
    SleepMs(300);
    cover.powered = false;
    for (int i = 0; i < 3; i++)
    {
        SleepMs(4000);
        CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
    }
    CHECK(WaitForMove(id) == -(int)WC_ERROR_COMMUNICATION);
    int elapsed = ElapsedMs(start);
    printf("given up after %d ms\n", elapsed);
    CHECK(elapsed >= 17500 && elapsed < 21500);
    WCCoverClose(id);
}

/* A position that isn't quite steady at the target after the direction was
 * reversed is no movement */
static void TestReversedJitter()
{
    SimulatedCover cover;
    cover.jitter = 0.6f;
    int id = cover.Register();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
    CHECK(WCCoverCloseCover(id) == WC_SUCCESS);
    int elapsed;
    CHECK(WaitForMove(id, &elapsed) == WC_COVER_STATE_CLOSED);
    printf("move ended after %d ms\n", elapsed);
    CHECK(elapsed > 6500 && elapsed < 9000);
    WCCoverClose(id);
}

/* Closing the device ends the move for the SDK, but the position from before
 * the move is never reported as the current one */
static void TestDisconnectWhileMoving()
{
    SimulatedCover cover;
    int id = cover.Register();
    for (int i = 0; i < 5; i++)
    {
        CHECK(WCCoverOpen(id) == WC_SUCCESS);
        cover.moveMs = 1000;
        CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
        SleepMs(300);
        std::thread closing([&] { WCCoverClose(id); });
        int state;
        while ((state = State(id)) == WC_COVER_STATE_MOVING)
        {
        }
        CHECK(state == -(int)WC_ERROR_INVALID_STATE);
        closing.join();
        /* Back to the start */
        SleepMs(1200);
        CHECK(WCCoverOpen(id) == WC_SUCCESS);
        CHECK(WCCoverCloseCover(id) == WC_SUCCESS);
        CHECK(WaitForMove(id) == WC_COVER_STATE_CLOSED);
        WCCoverClose(id);
    }
}

/* A status message with the old set angle doesn't end a move to the new one */
static void TestNewAngle()
{
    for (int commandMs : {200, 300, 400, 500})
    {
        SimulatedCover cover(nullptr, 150.0f);
        cover.commandMs = commandMs;
        cover.moveMs = 2500;
        int id = cover.Register();
        CHECK(WCCoverOpen(id) == WC_SUCCESS);
        CHECK(SetAngle(id, MASK_COVER_OPEN_POSITION, 250.0f) == WC_SUCCESS);
        CHECK(WCCoverOpenCover(id) == WC_SUCCESS);
        int elapsed;
        CHECK(WaitForMove(id, &elapsed) == WC_COVER_STATE_OPEN);
        printf("move ended after %d ms\n", elapsed);
        CHECK(elapsed > 2400);
        WC_COVER_STATUS status{};
        CHECK(WCCoverGetStatus(id, &status) == WC_SUCCESS);
        CHECK(status.currentPositionAngle == 250.0f && status.openPositionAngle == 250.0f);
        WCCoverClose(id);
    }
}

/* Impossible positions are ignored */
static void TestImplausibleStatus()
{
    for (float misread : {2000.0f, -500.0f, NAN, INFINITY})
    {
        SimulatedCover cover;
        cover.misread = misread;
        int id = cover.Register();
        CHECK(WCCoverOpen(id) == WC_SUCCESS);
        for (auto start = Clock::now(); ElapsedMs(start) < 500; SleepMs(5))
        {
            CHECK(State(id) == WC_COVER_STATE_CLOSED);
        }
        WCCoverClose(id);
    }
}

static std::vector<int> Scan()
{
    int count = 0, ids[WC_MAX_NUM];
    CHECK(WCCoverScan(&count, ids) == WC_SUCCESS);
    std::sort(ids, ids + count);
    return std::vector<int>(ids, ids + count);
}

/* A scan that didn't see the cover, which was just being plugged in, doesn't
 * forget it while it is opened */
static void TestScanWhileOpening()
{
    SimulatedCover cover;
    PlugIn({cover.PortName()});
    std::vector<int> ids = Scan();
    CHECK(ids.size() == 1);
    int id = ids.empty() ? 0 : ids[0];

    PlugIn({});
    for (int enumerationMs : {200, 400, 600})
    {
        g_enumerationMs = enumerationMs;
        std::thread scan([] { Scan(); });
        SleepMs(100);
        CHECK(WCCoverOpen(id) == WC_SUCCESS);
        scan.join();
        CHECK(State(id) == WC_COVER_STATE_CLOSED);
        CHECK(WCCoverClose(id) == WC_SUCCESS);
    }
    g_enumerationMs = 0;
    CHECK(Scan().empty());
}

/* The ids of two covers don't change places, whichever is plugged in */
static void TestIds()
{
    SimulatedCover first, second;
    PlugIn({first.PortName(), second.PortName()});
    CHECK(Scan() == std::vector<int>({0, 1}));
    for (int i = 0; i < 2; i++)
    {
        PlugIn({second.PortName()});
        CHECK(Scan() == std::vector<int>({1}));
        PlugIn({});
        CHECK(Scan().empty());
        PlugIn({second.PortName()});
        CHECK(Scan() == std::vector<int>({1}));
        PlugIn({first.PortName(), second.PortName()});
        CHECK(Scan() == std::vector<int>({0, 1}));
    }
    SimulatedCover third;
    PlugIn({third.PortName()});
    CHECK(Scan() == std::vector<int>({2}));
}

/* A single cover keeps its id on another USB socket */
static void TestIdsMoved()
{
    SimulatedCover here, there;
    for (int i = 0; i < 2; i++)
    {
        PlugIn({here.PortName()});
        CHECK(Scan() == std::vector<int>({0}));
        PlugIn({});
        CHECK(Scan().empty());
        PlugIn({there.PortName()});
        CHECK(Scan() == std::vector<int>({0}));
        PlugIn({});
        CHECK(Scan().empty());
    }
}

/* Holds a port the way another SDK's scan does */
static int HoldPort(const std::string &name)
{
    int fd = open(name.c_str(), O_RDWR | O_NOCTTY);
    CHECK(fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0 && ioctl(fd, TIOCEXCL) == 0);
    return fd;
}

static void ReleasePort(int fd)
{
    ioctl(fd, TIOCNXCL);
    close(fd);
}

/* Four scans in a row, 3.2 s each. The next one takes over without leaving a
 * gap, so the port is busy for 12.8 s. */
static void ScanByOthers(const std::string &name, int fd)
{
    for (int i = 0; i < 4; i++)
    {
        SleepMs(3200);
        if (i < 3)
        {
            ioctl(fd, TIOCNXCL);
            int next = open(name.c_str(), O_RDWR | O_NOCTTY);
            ioctl(next, TIOCEXCL);
            close(fd);
            fd = next;
            /* The waiting SDK may be testing the lock right now */
            for (int n = 0; flock(fd, LOCK_EX | LOCK_NB) != 0 && n < 100; n++)
            {
                SleepMs(1);
            }
        }
    }
    ReleasePort(fd);
}

/* The cover is not lost while other scans keep the port busy, whether or not
 * the SDK can watch the port */
static void TestPortScannedByOthers()
{
    if (!g_noInotify)
    {
        ReserveInotify(1);
    }
    SimulatedCover cover;
    int id = cover.Register();
    int fd = HoldPort(cover.PortName());
    std::thread others([&] { ScanByOthers(cover.PortName(), fd); });
    auto start = Clock::now();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    int elapsed = ElapsedMs(start);
    others.join();
    printf("opened after %d ms\n", elapsed);
    CHECK(elapsed >= 12800 && elapsed < 15500);
    WCCoverClose(id);
}

static void TestPortScannedUnwatched()
{
    g_noInotify = true;
    TestPortScannedByOthers();
}

/* A port one program keeps is given up sooner, or at once with a marker */
static void TestPortInUse()
{
    ReserveInotify(1);
    SimulatedCover cover;
    int id = cover.Register();
    int other = cover.Register();
    int fd = HoldPort(cover.PortName());

    auto start = Clock::now();
    CHECK(WCCoverOpen(id) == WC_ERROR_COMMUNICATION);
    int elapsed = ElapsedMs(start);
    printf("without marker: given up after %d ms\n", elapsed);
    CHECK(elapsed >= 6900 && elapsed < 7800);
    ReleasePort(fd);

    /* An open cover carries the marker, a closed one doesn't */
    CHECK(WCCoverOpen(other) == WC_SUCCESS);
    start = Clock::now();
    CHECK(WCCoverOpen(id) == WC_ERROR_COMMUNICATION);
    elapsed = ElapsedMs(start);
    printf("with marker: given up after %d ms\n", elapsed);
    CHECK(elapsed < 500);
    CHECK(WCCoverClose(other) == WC_SUCCESS);
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    WCCoverClose(id);
}

/* A port that is only locked, not exclusive. Several waiting scans must not
 * take each other for the program that uses it. */
static void TestPortLocked()
{
    ReserveInotify(3);
    SimulatedCover cover;
    int fd = open(cover.PortName().c_str(), O_RDWR | O_NOCTTY);
    CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0);

    int elapsed[3];
    std::thread waiting[3];
    for (int i = 0; i < 3; i++)
    {
        int id = cover.Register();
        waiting[i] = std::thread([&elapsed, id, i] {
            SleepMs(i < 2 ? 20 * i : 2500); /* A late one doesn't extend the time of the others */
            auto start = Clock::now();
            CHECK(WCCoverOpen(id) == WC_ERROR_COMMUNICATION);
            elapsed[i] = ElapsedMs(start);
        });
    }
    for (int i = 0; i < 3; i++)
    {
        waiting[i].join();
        printf("scan %d gave up after %d ms\n", i, elapsed[i]);
        CHECK(elapsed[i] > 6900 && elapsed[i] < 7800);
    }

    /* Found once the lock is gone */
    int id = cover.Register();
    std::thread release([&] { SleepMs(2000); close(fd); });
    auto start = Clock::now();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(ElapsedMs(start) >= 2000 && ElapsedMs(start) < 4000);
    release.join();
    WCCoverClose(id);
}

/* A link to a port, in a directory of its own, that can be switched over to
 * another port */
class LinkedPort
{
public:
    LinkedPort(const std::string &port, const std::string &next)
    {
        char path[] = "/tmp/test_simulated_cover-XXXXXX";
        if (!mkdtemp(path))
        {
            perror("temporary directory");
            exit(2);
        }
        m_directory = path;
        if (symlink(port.c_str(), Link().c_str()) != 0 || symlink(next.c_str(), Next().c_str()) != 0)
        {
            perror("link to the port");
            exit(2);
        }
    }
    ~LinkedPort()
    {
        unlink(Link().c_str());
        unlink(Next().c_str());
        rmdir(m_directory.c_str());
    }
    std::string Link() const { return m_directory + "/port"; }
    void Relink() { CHECK(rename(Next().c_str(), Link().c_str()) == 0); }

private:
    std::string Next() const { return m_directory + "/next"; }
    std::string m_directory;
};

/* A cached by-path link may now name another USB adapter. Even if it
 * answers like a cover, neither probe nor configure it. */
static void TestPortReplaced()
{
    SimulatedCover before, other;
    LinkedPort port(before.PortName(), other.PortName());
    int id = SimulatedCover::Register(port.Link());
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(WCCoverClose(id) == WC_SUCCESS);

    struct stat info{};
    CHECK(stat(other.PortName().c_str(), &info) == 0);
    g_otherDevice = info.st_rdev;
    port.Relink();

    int found = -1;
    CHECK(WCCoverScanPort(port.Link().c_str(), &found) == WC_ERROR_COMMUNICATION);
    CHECK(WCCoverOpen(id) == WC_ERROR_COMMUNICATION);
    CHECK(other.bytesReceived == 0);
    WCCoverClose(id);

    /* Even a link switched while Open waits on the original port must
     * not get the wake-up command. */
    LinkedPort busy(before.PortName(), other.PortName());
    int busyId = SimulatedCover::Register(busy.Link());
    int fd = HoldPort(before.PortName());
    std::thread swap([&] {
        SleepMs(250);
        busy.Relink();
    });
    CHECK(WCCoverOpen(busyId) == WC_ERROR_COMMUNICATION);
    swap.join();
    ReleasePort(fd);
    CHECK(other.bytesReceived == 0);
    WCCoverClose(busyId);
}

/* The port's name leads to another device while the SDK waits, as a by-path
 * link may do after replugging */
static void TestPortRelinked()
{
    ReserveInotify(2);
    SimulatedCover before, cover;
    LinkedPort port(before.PortName(), cover.PortName());
    int id = SimulatedCover::Register(port.Link());
    int fdBefore = HoldPort(before.PortName());
    int fd = HoldPort(cover.PortName());
    std::thread others([&] {
        SleepMs(4000);
        port.Relink();
        SleepMs(5000);
        ReleasePort(fd);
    });
    auto start = Clock::now();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    int elapsed = ElapsedMs(start);
    others.join();
    printf("opened after %d ms\n", elapsed);
    CHECK(elapsed >= 9000 && elapsed < 11500);
    WCCoverClose(id);
    ReleasePort(fdBefore);
}

/* The same if the first device is only locked and stays so, and the other one
 * is free */
static void TestPortRelinkedLocked()
{
    ReserveInotify(2);
    SimulatedCover before, cover;
    LinkedPort port(before.PortName(), cover.PortName());
    int id = SimulatedCover::Register(port.Link());
    int fdBefore = open(before.PortName().c_str(), O_RDWR | O_NOCTTY);
    CHECK(flock(fdBefore, LOCK_EX | LOCK_NB) == 0);
    std::thread others([&] { SleepMs(1000); port.Relink(); });
    auto start = Clock::now();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    int elapsed = ElapsedMs(start);
    others.join();
    printf("opened after %d ms\n", elapsed);
    CHECK(elapsed >= 1000 && elapsed < 3000);
    WCCoverClose(id);
    close(fdBefore);
}

/* Something else than a file in place of the marker doesn't block the SDK */
static void TestMarkerNotAFile()
{
    SimulatedCover cover;
    int id = cover.Register();
    unlink(cover.MarkerPath().c_str()); /* left behind by an earlier port of this number */
    CHECK(mkfifo(cover.MarkerPath().c_str(), 0644) == 0);
    int fd = HoldPort(cover.PortName());
    std::thread release([&] { SleepMs(1000); ReleasePort(fd); });
    auto start = Clock::now();
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    CHECK(ElapsedMs(start) < 3000);
    release.join();
    WCCoverClose(id);
}

static void SetSpeed(const std::string &name, speed_t speed)
{
    int fd = open(name.c_str(), O_RDWR | O_NOCTTY);
    struct termios tio;
    CHECK(tcgetattr(fd, &tio) == 0 && cfsetspeed(&tio, speed) == 0 && tcsetattr(fd, TCSANOW, &tio) == 0);
    close(fd);
}

static speed_t GetSpeed(const std::string &name)
{
    int fd = open(name.c_str(), O_RDWR | O_NOCTTY);
    struct termios tio;
    CHECK(tcgetattr(fd, &tio) == 0);
    close(fd);
    return cfgetospeed(&tio);
}

/* A port on which another device names itself is released without waiting for
 * the whole handshake timeout. A cover after a truncated or garbled line is
 * still found. */
static void TestOtherDevice()
{
    for (const char *line : {"WandererTilterM54A20250101A1.00A2.00A3.00A%.2fA\r\n",
                             "ZXWBPlusV3A20250101A%.2fA\r\n"})
    {
        SimulatedCover other(line);
        SetSpeed(other.PortName(), B115200);
        int id = other.Register();
        auto start = Clock::now();
        CHECK(WCCoverOpen(id) == WC_ERROR_COMMUNICATION);
        int elapsed = ElapsedMs(start);
        printf("other device rejected after %d ms\n", elapsed);
        CHECK(elapsed < 1500);
        /* It may be in use by a program that doesn't lock it */
        CHECK(GetSpeed(other.PortName()) == B115200);
    }
    for (const char *line : {"00A20.00A12.10A0A0A0A\r\nWandererCoverV4A20250404A20.00A150.00A%.2fA12.10A0A0A0A\r\n",
                             "WandererC\r\nWandererCoverV4A20250404A20.00A150.00A%.2fA12.10A0A0A0A\r\n"})
    {
        SimulatedCover cover(line);
        int id = cover.Register();
        CHECK(WCCoverOpen(id) == WC_SUCCESS);
        WCCoverClose(id);
    }

    SimulatedCover cover;
    cover.garbled = true;
    int id = cover.Register();
    std::thread transmission([&] { SleepMs(1200); cover.garbled = false; });
    CHECK(WCCoverOpen(id) == WC_SUCCESS);
    transmission.join();
    WCCoverClose(id);
}

int main(int argc, char *argv[])
{
    const std::map<std::string, std::function<void()>> scenarios = {
        {"formats", TestFormats},
        {"commands", TestCommands},
        {"late_status", TestLateStatus},
        {"settling", TestSettling},
        {"stops_short", TestStopsShort},
        {"already_there", TestAlreadyThere},
        {"reversed", TestReversed},
        {"reversed_short", TestReversedShort},
        {"config_while_moving", TestConfigWhileMoving},
        {"angle_limits", TestAngleLimits},
        {"power_loss", TestPowerLoss},
        {"power_loss_moving", TestPowerLossMoving},
        {"reversed_jitter", TestReversedJitter},
        {"disconnect_while_moving", TestDisconnectWhileMoving},
        {"new_angle", TestNewAngle},
        {"implausible_status", TestImplausibleStatus},
        {"scan_while_opening", TestScanWhileOpening},
        {"ids", TestIds},
        {"ids_moved", TestIdsMoved},
        {"port_scanned_by_others", TestPortScannedByOthers},
        {"port_scanned_unwatched", TestPortScannedUnwatched},
        {"port_in_use", TestPortInUse},
        {"port_locked", TestPortLocked},
        {"port_replaced", TestPortReplaced},
        {"port_relinked", TestPortRelinked},
        {"port_relinked_locked", TestPortRelinkedLocked},
        {"marker_not_a_file", TestMarkerNotAFile},
        {"other_device", TestOtherDevice},
    };

    auto scenario = scenarios.find(argc == 2 ? argv[1] : "");
    if (scenario == scenarios.end())
    {
        printf("Usage: %s <scenario>\n", argv[0]);
        for (const auto &entry : scenarios)
        {
            printf("  %s\n", entry.first.c_str());
        }
        return 2;
    }

    scenario->second();
    printf("%s: %s\n", argv[1], g_failures == 0 ? "OK" : "FAILED");
    return g_failures == 0 ? 0 : 1;
}
