// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "waylandcapture.h"
#include "base/event_loop.h"

#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <gtest/gtest.h>
#include <thread>
#include <wayland-server.h>

extern "C" {
extern const wl_interface ext_output_image_capture_source_manager_v1_interface;
extern const wl_interface ext_image_copy_capture_manager_v1_interface;
}

namespace {

constexpr char socketName[] = "portal-capture-test";

class Display
{
public:
    void start(bool capture)
    {
        ASSERT_EQ(wl_display_add_socket(m_display, socketName), 0);
        ASSERT_EQ(wl_display_init_shm(m_display), 0);
        if (capture) {
            for (const auto *interface : {&ext_output_image_capture_source_manager_v1_interface,
                                          &ext_image_copy_capture_manager_v1_interface}) {
                ASSERT_TRUE(wl_global_create(m_display, interface, 1, nullptr,
                                             [](wl_client *, void *, uint32_t, uint32_t) {}));
            }
        }
        m_thread = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                wl_event_loop_dispatch(wl_display_get_event_loop(m_display), 10);
                wl_display_flush_clients(m_display);
            }
        });
    }

    ~Display()
    {
        if (m_thread.joinable()) {
            m_thread.request_stop();
            m_thread.join();
        }
        wl_display_destroy_clients(m_display);
        wl_display_destroy(m_display);
    }

private:
    wl_display *m_display = wl_display_create();
    std::jthread m_thread;
};

TEST(WaylandCaptureTest, ReconnectsBeforeTheEventLoopDispatchesTheHangup)
{
    WaylandCapture capture;
    int losses = 0;
    auto subscription = capture.disconnected.connect([&] {
        ++losses;
        capture.flush();
    });
    {
        Display first;
        first.start(true);
        ASSERT_TRUE(capture.connectToDisplay(socketName));
        ASSERT_TRUE(capture.captureAvailable());
        ASSERT_TRUE(capture.connectToDisplay(socketName));
        EXPECT_EQ(losses, 0);
        const int fd = memfd_create("test-buffer", MFD_CLOEXEC);
        ASSERT_GE(fd, 0);
        ASSERT_EQ(ftruncate(fd, 4), 0);
        auto *buffer = capture.createShmBuffer(fd, {1, 1}, 4);
        close(fd);
        ASSERT_NE(buffer, nullptr);
        wl_buffer_destroy(buffer);
    }
    Display next;
    next.start(true);
    ASSERT_TRUE(capture.connectToDisplay(socketName));
    cutefish::base::EventLoop::current()->dispatch();
    EXPECT_TRUE(capture.captureAvailable());
    EXPECT_EQ(losses, 1);
}

TEST(WaylandCaptureTest, RetriesWhenCaptureGlobalsWereMissing)
{
    Display first;
    first.start(false);
    WaylandCapture capture;
    ASSERT_TRUE(capture.connectToDisplay(socketName));
    ASSERT_FALSE(capture.captureAvailable());
    int losses = 0;
    auto subscription = capture.disconnected.connect([&] { ++losses; });
    ASSERT_TRUE(capture.connectToDisplay(socketName));
    EXPECT_EQ(losses, 1);
}

} // namespace
