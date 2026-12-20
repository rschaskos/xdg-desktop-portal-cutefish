// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

// org.freedesktop.impl.portal.RemoteDesktop against a stand-in compositor that
// offers only the computer-control global, so a session that asks for no
// screen sources (input only) can be driven from the first call to the input.

#include "portaltest.h"

#include "remotedesktopportal.h"

#include <cutefish-computer-control-v1-server-protocol.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <wayland-server.h>

namespace {

const std::string kRemoteDesktop = "org.freedesktop.impl.portal.RemoteDesktop";
constexpr char kSocket[] = "portal-remote-desktop-test";

// A Wayland server on a thread of its own. What the portal sends to the
// control is kept as text, in the order it arrived.
class FakeCompositor
{
public:
    enum class Answer { Grant, Deny };

    explicit FakeCompositor(Answer answer)
        : m_answer(answer)
    {
        EXPECT_EQ(wl_display_add_socket(m_display, kSocket), 0);
        m_global = wl_global_create(m_display, &cutefish_computer_control_manager_v1_interface, 1, this,
                                    [](wl_client *client, void *data, uint32_t version, uint32_t id) {
                                        static_cast<FakeCompositor *>(data)->bindManager(client, version, id);
                                    });
        m_thread = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                wl_event_loop_dispatch(wl_display_get_event_loop(m_display), 5);
                runQueued();
                wl_display_flush_clients(m_display);
            }
        });
    }

    ~FakeCompositor()
    {
        m_thread.request_stop();
        m_thread.join();
        wl_display_destroy_clients(m_display);
        wl_display_destroy(m_display);
    }

    std::vector<std::string> requests()
    {
        std::lock_guard lock(m_mutex);
        return m_requests;
    }

    int controlRequests()
    {
        std::lock_guard lock(m_mutex);
        return m_controlRequests;
    }

    std::string agent()
    {
        std::lock_guard lock(m_mutex);
        return m_agent;
    }

    // Takes the control away, as the user stopping it would.
    void revoke(uint32_t reason)
    {
        std::lock_guard lock(m_mutex);
        m_queue.push_back([this, reason] {
            if (m_control)
                cutefish_computer_control_v1_send_revoked(m_control, reason);
        });
    }

private:
    void record(const std::string &text)
    {
        std::lock_guard lock(m_mutex);
        m_requests.push_back(text);
    }

    void runQueued()
    {
        std::vector<std::function<void()>> queue;
        {
            std::lock_guard lock(m_mutex);
            queue.swap(m_queue);
        }
        for (auto &job : queue)
            job();
    }

    static FakeCompositor *self(wl_resource *resource)
    {
        return static_cast<FakeCompositor *>(wl_resource_get_user_data(resource));
    }

    static void destroy(wl_client *, wl_resource *resource) { wl_resource_destroy(resource); }

    void bindManager(wl_client *client, uint32_t version, uint32_t id)
    {
        static const struct cutefish_computer_control_manager_v1_interface implementation = {
                destroy,
                [](wl_client *client, wl_resource *resource, uint32_t id, const char *agent) {
                    self(resource)->requestControl(client, id, agent);
                },
        };
        wl_resource *resource = wl_resource_create(client, &cutefish_computer_control_manager_v1_interface,
                                                   int(version), id);
        wl_resource_set_implementation(resource, &implementation, this, nullptr);
    }

    void requestControl(wl_client *client, uint32_t id, const char *agent)
    {
        static const struct cutefish_computer_control_v1_interface implementation = {
                destroy,
                [](wl_client *, wl_resource *r, wl_fixed_t x, wl_fixed_t y) {
                    char text[64];
                    std::snprintf(text, sizeof(text), "motion %.1f %.1f", wl_fixed_to_double(x),
                                  wl_fixed_to_double(y));
                    self(r)->record(text);
                },
                [](wl_client *, wl_resource *r, uint32_t button, uint32_t state) {
                    self(r)->record("button " + std::to_string(button) + " " + std::to_string(state));
                },
                [](wl_client *, wl_resource *r, int32_t horizontal, int32_t vertical) {
                    self(r)->record("axis " + std::to_string(horizontal) + " " + std::to_string(vertical));
                },
                [](wl_client *, wl_resource *r, uint32_t key, uint32_t state) {
                    self(r)->record("key " + std::to_string(key) + " " + std::to_string(state));
                },
                [](wl_client *, wl_resource *r, uint32_t keysym, uint32_t state) {
                    self(r)->record("keysym " + std::to_string(keysym) + " " + std::to_string(state));
                },
                nullptr,
                nullptr,
                nullptr,
                // Asked for on the grant, to learn where the pointer is.
                [](wl_client *, wl_resource *r) { cutefish_computer_control_v1_send_pointer(r, 0, 0); },
                nullptr,
                nullptr,
                nullptr,
                nullptr,
        };
        wl_resource *control = wl_resource_create(client, &cutefish_computer_control_v1_interface, 1, id);
        wl_resource_set_implementation(control, &implementation, this, [](wl_resource *resource) {
            FakeCompositor *compositor = self(resource);
            if (compositor->m_control == resource)
                compositor->m_control = nullptr;
        });
        {
            std::lock_guard lock(m_mutex);
            ++m_controlRequests;
            m_agent = agent;
        }
        m_control = control;
        if (m_answer == Answer::Grant)
            cutefish_computer_control_v1_send_granted(control);
        else
            cutefish_computer_control_v1_send_revoked(control, CUTEFISH_COMPUTER_CONTROL_V1_REVOKE_REASON_DENIED);
    }

    wl_display *m_display = wl_display_create();
    wl_global *m_global = nullptr;
    wl_resource *m_control = nullptr;
    const Answer m_answer;
    std::mutex m_mutex;
    std::vector<std::string> m_requests;
    std::vector<std::function<void()>> m_queue;
    int m_controlRequests = 0;
    std::string m_agent;
    std::jthread m_thread;
};

// Puts an environment variable back as it was when the test is over, so the
// tests that follow in the same process do not see what this one set.
class EnvGuard
{
public:
    explicit EnvGuard(const char *name)
        : m_name(name)
    {
        if (const char *value = std::getenv(name))
            m_old = value;
    }

    ~EnvGuard()
    {
        if (m_old)
            setenv(m_name, m_old->c_str(), 1);
        else
            unsetenv(m_name);
    }

private:
    const char *m_name;
    std::optional<std::string> m_old;
};

class RemoteDesktopTest : public PortalTest
{
protected:
    void SetUp() override
    {
        // Without this the pointer is wiggled after a release, which would
        // add requests the tests are not about.
        setenv("CUTEFISH_PORTAL_NUDGE", "0", 1);
        // The tests that are not about KRdp send plain evdev keycodes.
        setenv("CUTEFISH_PORTAL_KRDP_KEYS", "0", 1);
        startPortal();
        remote = std::make_unique<RemoteDesktopPortal>(portalBus.get(), screenCast.get());
        ASSERT_TRUE(remote->publish());
        base::dbus::MatchRule rule;
        rule.interface = kSessionInterface;
        rule.member = "Closed";
        subscriptions.push_back(client.connection->subscribe(
                rule, [this](const base::dbus::Message &message) { closed.push_back(message.path()); }));
        client.callService("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetId");
    }

    void TearDown() override
    {
        remote.reset();
        compositor.reset();
        PortalTest::TearDown();
    }

    void startCompositor(FakeCompositor::Answer answer = FakeCompositor::Answer::Grant)
    {
        compositor = std::make_unique<FakeCompositor>(answer);
        setenv("WAYLAND_DISPLAY", kSocket, 1);
    }

    static std::pair<uint32_t, VariantMap> result(const Reply &reply)
    {
        uint32_t response = 9;
        VariantMap results;
        EXPECT_TRUE(reply.read(response, results)) << reply.error().message;
        return {response, results};
    }

    Reply create(const std::string &name, Client *from = nullptr)
    {
        return (from ? *from : client)
                .call(kRemoteDesktop, "CreateSession", ObjectPath {kRequest + name}, ObjectPath {kSession + name},
                      std::string("org.test.Remote"), VariantMap());
    }

    Reply select(const std::string &name, const VariantMap &options, Client *from = nullptr)
    {
        return (from ? *from : client)
                .call(kRemoteDesktop, "SelectDevices", ObjectPath {kRequest + name}, ObjectPath {kSession + name},
                      std::string("org.test.Remote"), options);
    }

    Reply start(const std::string &name)
    {
        return client.call(kRemoteDesktop, "Start", ObjectPath {kRequest + name}, ObjectPath {kSession + name},
                           std::string("org.test.Remote"), std::string(), VariantMap());
    }

    // A session that wants keyboard and pointer, up to the answer to Start.
    std::pair<uint32_t, VariantMap> open(const std::string &name, uint32_t types = 3)
    {
        EXPECT_EQ(result(create(name)).first, 0u);
        EXPECT_EQ(result(select(name, {{"types", Variant(types)}})).first, 0u);
        return result(start(name));
    }

    template<typename... Args>
    void notify(const std::string &name, const std::string &method, const Args &...args)
    {
        const Reply reply = client.call(kRemoteDesktop, method, ObjectPath {kSession + name}, VariantMap(), args...);
        EXPECT_FALSE(reply.isError()) << method << ": " << reply.error().message;
    }

    bool exists(const std::string &name)
    {
        return !client.callAt(kSession + name, "org.freedesktop.DBus.Properties", "Get", kSessionInterface,
                              std::string("version"))
                        .isError();
    }

    // What the compositor has been sent, once there are `count` requests.
    std::vector<std::string> received(size_t count)
    {
        EXPECT_TRUE(runUntil([&] { return compositor->requests().size() >= count; }));
        return compositor->requests();
    }

    EnvGuard m_display {"WAYLAND_DISPLAY"};
    EnvGuard m_nudge {"CUTEFISH_PORTAL_NUDGE"};
    EnvGuard m_keys {"CUTEFISH_PORTAL_KRDP_KEYS"};
    std::unique_ptr<FakeCompositor> compositor;
    std::unique_ptr<RemoteDesktopPortal> remote;
    std::vector<std::string> closed;
};

TEST_F(RemoteDesktopTest, Properties)
{
    const Reply reply = client.call("org.freedesktop.DBus.Properties", "GetAll", kRemoteDesktop);
    ASSERT_FALSE(reply.isError()) << reply.error().message;
    VariantMap properties;
    ASSERT_TRUE(reply.read(properties));
    EXPECT_EQ(properties.at("version").value<uint32_t>(), 2u);
    // Keyboard and pointer; there is no virtual touch device.
    EXPECT_EQ(properties.at("AvailableDeviceTypes").value<uint32_t>(), 3u);
}

TEST_F(RemoteDesktopTest, GrantedSessionForwardsKeyboardAndPointer)
{
    startCompositor();
    const auto [response, results] = open("grant");
    ASSERT_EQ(response, 0u);
    EXPECT_EQ(results.at("devices").value<uint32_t>(), 3u);
    EXPECT_EQ(compositor->controlRequests(), 1);
    // The compositor shows the application's name in the consent dialog.
    EXPECT_EQ(compositor->agent(), "org.test.Remote");

    notify("grant", "NotifyPointerMotion", 10.0, 20.0);
    notify("grant", "NotifyPointerButton", int32_t(272), uint32_t(1));
    notify("grant", "NotifyPointerButton", int32_t(272), uint32_t(0));
    notify("grant", "NotifyKeyboardKeycode", int32_t(30), uint32_t(1));
    notify("grant", "NotifyKeyboardKeycode", int32_t(30), uint32_t(0));
    notify("grant", "NotifyKeyboardKeysym", int32_t(0x61), uint32_t(1));
    notify("grant", "NotifyPointerAxisDiscrete", uint32_t(0), int32_t(3));
    notify("grant", "NotifyPointerAxisDiscrete", uint32_t(1), int32_t(-2));
    EXPECT_EQ(received(8), (std::vector<std::string> {"motion 10.0 20.0", "button 272 1", "button 272 0", "key 30 1",
                                                      "key 30 0", "keysym 97 1", "axis 0 3", "axis -2 0"}));
}

TEST_F(RemoteDesktopTest, SmoothScrollingAccumulatesIntoWheelClicks)
{
    startCompositor();
    ASSERT_EQ(open("smooth").first, 0u);
    // 15 units make a click; the remainder waits for the next event.
    notify("smooth", "NotifyPointerAxis", 0.0, 10.0);
    notify("smooth", "NotifyPointerAxis", 0.0, 10.0);
    notify("smooth", "NotifyPointerAxis", 0.0, 40.0);
    EXPECT_EQ(received(2), (std::vector<std::string> {"axis 0 1", "axis 0 3"}));
}

TEST_F(RemoteDesktopTest, DeniedByTheUserIsACancel)
{
    startCompositor(FakeCompositor::Answer::Deny);
    EXPECT_EQ(open("deny").first, 1u);
    // The session is of no use to anyone now.
    EXPECT_TRUE(runUntil([&] { return !exists("deny"); }));
    notify("deny", "NotifyKeyboardKeycode", int32_t(30), uint32_t(1));
    runFor(100ms);
    EXPECT_TRUE(compositor->requests().empty());
}

TEST_F(RemoteDesktopTest, FailsWhenTheCompositorOffersNoControl)
{
    // Nothing listens on this display.
    setenv("WAYLAND_DISPLAY", "portal-remote-desktop-absent", 1);
    EXPECT_EQ(open("absent").first, 2u);
    EXPECT_TRUE(runUntil([&] { return !exists("absent"); }));
}

TEST_F(RemoteDesktopTest, NoDevicesNeedNoControl)
{
    startCompositor();
    const auto [response, results] = open("none", 0);
    ASSERT_EQ(response, 0u);
    EXPECT_EQ(results.at("devices").value<uint32_t>(), 0u);
    EXPECT_EQ(compositor->controlRequests(), 0);
}

TEST_F(RemoteDesktopTest, DevicesAreLimitedToWhatWasSelected)
{
    startCompositor();
    // Keyboard only: the pointer calls are ignored.
    const auto [response, results] = open("keyboard", 1);
    ASSERT_EQ(response, 0u);
    EXPECT_EQ(results.at("devices").value<uint32_t>(), 1u);
    notify("keyboard", "NotifyPointerButton", int32_t(272), uint32_t(1));
    notify("keyboard", "NotifyKeyboardKeycode", int32_t(30), uint32_t(1));
    EXPECT_EQ(received(1), (std::vector<std::string> {"key 30 1"}));
    runFor(50ms);
    EXPECT_EQ(compositor->requests().size(), 1u);
}

TEST_F(RemoteDesktopTest, InputBeforeStartIsIgnored)
{
    startCompositor();
    ASSERT_EQ(result(create("early")).first, 0u);
    ASSERT_EQ(result(select("early", {})).first, 0u);
    notify("early", "NotifyKeyboardKeycode", int32_t(30), uint32_t(1));
    runFor(50ms);
    EXPECT_EQ(compositor->controlRequests(), 0);
    EXPECT_TRUE(compositor->requests().empty());
}

TEST_F(RemoteDesktopTest, OnlyTheOwnerOfASessionCanDriveIt)
{
    startCompositor();
    ASSERT_EQ(open("owner").first, 0u);
    Client other;
    EXPECT_EQ(result(select("owner", {}, &other)).first, 2u);
    const Reply reply = other.call(kRemoteDesktop, "NotifyKeyboardKeycode", ObjectPath {kSession + "owner"},
                                   VariantMap(), int32_t(30), uint32_t(1));
    EXPECT_FALSE(reply.isError());
    runFor(50ms);
    EXPECT_TRUE(compositor->requests().empty());
}

TEST_F(RemoteDesktopTest, ARevokedControlClosesTheSession)
{
    startCompositor();
    ASSERT_EQ(open("revoke").first, 0u);
    compositor->revoke(CUTEFISH_COMPUTER_CONTROL_V1_REVOKE_REASON_STOPPED);
    ASSERT_TRUE(runUntil([&] { return !closed.empty() && closed[0] == kSession + "revoke"; }));
    notify("revoke", "NotifyKeyboardKeycode", int32_t(30), uint32_t(1));
    runFor(50ms);
    EXPECT_TRUE(compositor->requests().empty());
}

TEST_F(RemoteDesktopTest, ASessionNeedsDistinctPathsAndValidOptions)
{
    startCompositor();
    ASSERT_EQ(result(create("twice")).first, 0u);
    EXPECT_EQ(result(create("twice")).first, 2u);
    EXPECT_EQ(result(select("twice", {{"persist_mode", Variant(uint32_t(9))}})).first, 2u);
    EXPECT_EQ(result(select("unknown", {})).first, 2u);
}

// KRdp 6.3.5's keyboard: codes 8 below evdev, a state of 0 for presses as well
// as releases, and a release of the modifiers when the session closes.
class KrdpKeysTest : public RemoteDesktopTest
{
protected:
    void SetUp() override
    {
        RemoteDesktopTest::SetUp();
        unsetenv("CUTEFISH_PORTAL_KRDP_KEYS");
    }

    // The first 1.5 s after the grant are the release-everything KRdp sends
    // when a session starts.
    void openAndSettle(const std::string &name)
    {
        startCompositor();
        ASSERT_EQ(open(name).first, 0u);
        notify(name, "NotifyKeyboardKeycode", int32_t(22), uint32_t(0));
        runFor(50ms);
        EXPECT_TRUE(compositor->requests().empty());
        runFor(1500ms);
    }
};

TEST_F(KrdpKeysTest, KeycodesGetTheEvdevOffsetAndStatesAreWorkedOut)
{
    openAndSettle("keys");
    // The same state of 0 presses a key that is up and releases one that is down.
    notify("keys", "NotifyKeyboardKeycode", int32_t(22), uint32_t(0));
    notify("keys", "NotifyKeyboardKeycode", int32_t(22), uint32_t(0));
    // Esc is sent as -7, below zero.
    notify("keys", "NotifyKeyboardKeycode", int32_t(-7), uint32_t(0));
    notify("keys", "NotifyKeyboardKeycode", int32_t(-7), uint32_t(0));
    // A client that does say it is a press is believed.
    notify("keys", "NotifyKeyboardKeycode", int32_t(22), uint32_t(1));
    EXPECT_EQ(received(5), (std::vector<std::string> {"key 30 1", "key 30 0", "key 1 1", "key 1 0", "key 30 1"}));
}

TEST_F(KrdpKeysTest, TheReleaseOfTheModifiersAtTheEndIsDropped)
{
    openAndSettle("teardown");
    for (int32_t code : {29, 97, 42, 54, 56, 100, 125, 126})
        notify("teardown", "NotifyKeyboardKeycode", code, uint32_t(0));
    runFor(150ms);
    EXPECT_TRUE(compositor->requests().empty());
}

TEST_F(KrdpKeysTest, TypingThatStartsLikeTheTeardownIsDelivered)
{
    openAndSettle("typing");
    // Ctrl, then something else: what was held back is real typing.
    notify("typing", "NotifyKeyboardKeycode", int32_t(29), uint32_t(0));
    notify("typing", "NotifyKeyboardKeycode", int32_t(22), uint32_t(0));
    EXPECT_EQ(received(2), (std::vector<std::string> {"key 37 1", "key 30 1"}));
}

} // namespace
