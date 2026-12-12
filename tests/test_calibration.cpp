// SPDX-License-Identifier: GPL-3.0-or-later
// Calibration pattern generator (Resolve protocol) and LUT choice.
#include "control/pattern_gen.hpp"
#include "core/settings.hpp"
#include "test.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace kestrel;

TEST(resolve_xml_parses_colour_background_and_window)
{
    Patch p;
    CHECK(parse_resolve_patch(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?><calibration>"
        "<color red=\"512\" green=\"1023\" blue=\"0\" bits=\"10\"/>"
        "<background red=\"168\" green=\"168\" blue=\"168\" bits=\"10\"/>"
        "<geometry x=\"0.3519\" y=\"0.2023\" cx=\"0.3281\" cy=\"0.5076\"/></calibration>", &p));
    CHECK(p.valid && p.bits == 10);
    CHECK_NEAR(p.fg[0], 512.0 / 1023, 1e-6);
    CHECK_NEAR(p.fg[1], 1.0, 1e-6);
    CHECK_NEAR(p.fg[2], 0.0, 1e-6);
    CHECK_NEAR(p.bg[1], 168.0 / 1023, 1e-6);
    CHECK_NEAR(p.rect[0], 0.3519, 1e-6);
    CHECK_NEAR(p.rect[3], 0.5076, 1e-6);
    CHECK(p.fg_code[0] == 512);
}

TEST(resolve_xml_defaults_and_rejects)
{
    Patch p;
    // 8-bit, no background (black), no geometry (full field).
    CHECK(parse_resolve_patch("<calibration><color red='255' green='128' blue='0' bits='8'/></calibration>", &p));
    CHECK_NEAR(p.fg[1], 128.0 / 255, 1e-6);
    CHECK(p.bg[0] == 0 && p.rect[2] == 1 && p.rect[3] == 1);
    CHECK(!parse_resolve_patch("<calibration><background red='1' green='1' blue='1'/></calibration>", &p));
    CHECK(!parse_resolve_patch("nonsense", &p));
}

// A one-shot "calibration software": listens, sends framed patches, keeps the
// connection open for a moment.
struct FakeCalman {
    int lfd = -1, port = 0;
    std::thread t;
    explicit FakeCalman(std::vector<std::string> msgs)
    {
        lfd = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(lfd, (sockaddr *)&a, sizeof a);
        socklen_t len = sizeof a;
        getsockname(lfd, (sockaddr *)&a, &len);
        port = ntohs(a.sin_port);
        listen(lfd, 1);
        t = std::thread([this, msgs] {
            int fd = accept(lfd, nullptr, nullptr);
            for (const auto &m : msgs) {
                uint32_t n = htonl(uint32_t(m.size()));
                send(fd, &n, 4, 0);
                send(fd, m.data(), m.size(), 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            close(fd);
        });
    }
    ~FakeCalman()
    {
        t.join();
        close(lfd);
    }
};

TEST(generator_receives_framed_patches)
{
    FakeCalman cal({"<calibration><color red=\"100\" green=\"100\" blue=\"100\" bits=\"10\"/></calibration>",
                    "<calibration><color red=\"940\" green=\"64\" blue=\"64\" bits=\"10\"/></calibration>"});
    PatternGenerator g;
    g.configure(true, "127.0.0.1", cal.port);
    for (int i = 0; i < 100 && g.received() < 2; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(g.received() == 2);
    Patch p = g.patch();
    CHECK(p.valid && p.fg_code[0] == 940 && p.fg_code[1] == 64);
    CHECK(g.connected());
    g.configure(false, "", 0); // off: clears the patch
    CHECK(!g.patch().valid);
}

TEST(generator_reports_an_unreachable_host)
{
    // A port nothing listens on: bind one, read its number, close it. (Port 1
    // is not safe: on kestrel2 something accepts connections there.)
    int free_port = 0;
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof a;
        if (fd >= 0 && bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0 &&
            getsockname(fd, reinterpret_cast<sockaddr *>(&a), &len) == 0)
            free_port = ntohs(a.sin_port);
        if (fd >= 0)
            close(fd);
    }
    CHECK(free_port > 0);
    PatternGenerator g;
    g.configure(true, "127.0.0.1", free_port);
    for (int i = 0; i < 100 && g.last_error().empty(); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(g.last_error().find("cannot connect") != std::string::npos);
    CHECK(!g.connected());
}

TEST(calibration_mode_is_never_saved)
{
    Settings s;
    s.calibration.generator = "resolve";
    s.calibration.generator_host = "10.0.0.5";
    std::string path = "/tmp/kestrel_test_calib.json";
    CHECK(save_settings(path, s));
    Settings r;
    CHECK(load_settings(path, r));
    CHECK(r.calibration.generator == "off");
    CHECK(r.calibration.generator_host == "10.0.0.5"); // the address is kept for next time
    std::remove(path.c_str());
}
