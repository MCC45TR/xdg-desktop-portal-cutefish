// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

// The portals on a private session bus, served from this process on its own
// connection, with mock Cutefish services, ScreenSaver and file and application choosers.

#pragma once

#include "appchooserportal.h"
#include "filechooserportal.h"
#include "inhibitportal.h"
#include "screencastportal.h"
#include "settingsportal.h"
#include "waylandcapture.h"

#include "base/dbus.h"
#include "base/event_loop.h"
#include "base/file.h"
#include "base/json.h"
#include "base/process.h"
#include "base/url.h"

#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <poll.h>
#include <string>
#include <tuple>
#include <unistd.h>
#include <vector>

using namespace cutefish;
using base::dbus::Connection;
using base::dbus::MethodCall;
using base::dbus::ObjectPath;
using base::dbus::Reply;
using base::dbus::Variant;
using base::dbus::VariantMap;
using namespace std::chrono_literals;

extern char **environ;

static const std::string kService = "org.freedesktop.impl.portal.desktop.cutefish";
static const std::string kPath = "/org/freedesktop/portal/desktop";
static const std::string kSettings = "org.freedesktop.impl.portal.Settings";
static const std::string kNamespace = "org.freedesktop.appearance";
static const std::string kRequest = "/org/freedesktop/portal/desktop/request/test/";
static const std::string kSession = "/org/freedesktop/portal/desktop/session/test/";
static const std::string kScreenCast = "org.freedesktop.impl.portal.ScreenCast";
static const std::string kSessionInterface = "org.freedesktop.impl.portal.Session";
static const std::string kFrontend = "/usr/libexec/xdg-desktop-portal";

using Filter = std::tuple<std::string, std::vector<std::tuple<uint32_t, std::string>>>;

inline base::EventLoop *g_loop = nullptr;

// Runs the loop until done() holds or the timeout passes; returns done().
inline bool runUntil(const std::function<bool()> &done, std::chrono::milliseconds timeout = 5s)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    g_loop->dispatch();
    while (!done()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return done();
        pollfd ready {g_loop->fd(), POLLIN, 0};
        poll(&ready, 1, 5);
        g_loop->dispatch();
    }
    return true;
}

inline void runFor(std::chrono::milliseconds duration)
{
    runUntil([] { return false; }, duration);
}

inline std::unique_ptr<Connection> openConnection()
{
    return Connection::open(Connection::Bus::Session, g_loop);
}

// Another process on the bus: calls that wait on the loop, so the portal in
// this process answers meanwhile.
struct Client
{
    std::unique_ptr<Connection> connection = openConnection();

    template<typename... Args>
    base::dbus::PendingCall callAsync(std::optional<Reply> &reply, const std::string &service, const std::string &path,
                                      const std::string &interface, const std::string &method, const Args &...args)
    {
        base::dbus::Message message = connection->newMethodCall(service, path, interface, method);
        message.append(args...);
        return connection->callAsync(message, [&reply](const Reply &r) { reply = r; });
    }

    template<typename... Args>
    Reply callService(const std::string &service, const std::string &path, const std::string &interface,
                      const std::string &method, const Args &...args)
    {
        std::optional<Reply> reply;
        base::dbus::PendingCall pending = callAsync(reply, service, path, interface, method, args...);
        EXPECT_TRUE(runUntil([&] { return reply.has_value(); })) << method;
        return reply.value_or(Reply());
    }

    template<typename... Args>
    Reply call(const std::string &interface, const std::string &method, const Args &...args)
    {
        return callService(kService, kPath, interface, method, args...);
    }

    template<typename... Args>
    Reply callAt(const std::string &path, const std::string &interface, const std::string &method,
                 const Args &...args)
    {
        return callService(kService, path, interface, method, args...);
    }

    bool owned(const std::string &name)
    {
        return callService("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                           name)
                .value<bool>()
                .value_or(false);
    }
};

// org.cutefish.Services' appearance object.
struct AppearanceService
{
    std::unique_ptr<Connection> connection = openConnection();
    base::dbus::Object object {connection.get(), "/org/cutefish/Services/Appearance",
                               "org.cutefish.Services.Appearance"};
    bool dark = false;

    AppearanceService()
    {
        object.addProperty("isDarkMode", [this] { return dark; });
        object.addSignal("darkModeChanged", "b");
        object.publish();
    }

    void own(bool value)
    {
        dark = value;
        EXPECT_TRUE(connection->requestName("org.cutefish.Services"));
    }

    void release() { connection->releaseName("org.cutefish.Services"); }

    void change(bool value)
    {
        dark = value;
        object.emitSignal("darkModeChanged", value);
    }
};

// File Manager's org.cutefish.FileChooser; Open waits without a reply.
struct ChooserService
{
    std::unique_ptr<Connection> connection = openConnection();
    base::dbus::Object object {connection.get(), "/org/cutefish/FileChooser", "org.cutefish.FileChooser"};
    std::optional<std::string> reply;
    std::vector<std::pair<std::string, std::vector<std::string>>> calls;
    std::vector<MethodCall> pending;

    explicit ChooserService(std::optional<std::string> answer = std::nullopt)
        : reply(std::move(answer))
    {
        object.addMethod("Open", "ss", "s", [this](MethodCall &call) {
            std::string id;
            std::string payload;
            call.read(id, payload);
            calls.push_back({"Open", {id, payload}});
            if (reply)
                call.reply(*reply);
            else
                pending.push_back(call);
        });
        object.addMethod("Close", "s", "", [this](MethodCall &call) {
            std::string id;
            call.read(id);
            calls.push_back({"Close", {id}});
            call.reply();
        });
        object.publish();
        EXPECT_TRUE(connection->requestName("org.cutefish.FileChooser"));
    }

    base::json::Value request() const
    {
        EXPECT_EQ(calls.size(), 1u);
        if (calls.empty())
            return {};
        EXPECT_EQ(calls[0].first, "Open");
        return base::json::Value::parse(calls[0].second[1]).value_or(base::json::Value());
    }
};

// org.freedesktop.ScreenSaver, handing out cookies.
struct ScreenSaverService
{
    std::unique_ptr<Connection> connection = openConnection();
    base::dbus::Object object {connection.get(), "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver"};
    std::map<uint32_t, std::pair<std::string, std::string>> cookies;
    uint32_t nextCookie = 0;
    bool delay = false;
    bool fail = false;
    std::optional<std::pair<MethodCall, uint32_t>> delayed;

    ScreenSaverService()
    {
        object.addMethod("Inhibit", "ss", "u", [this](MethodCall &call) {
            if (fail) {
                call.replyError("org.freedesktop.DBus.Error.Failed", "Unavailable");
                return;
            }
            std::string app;
            std::string reason;
            call.read(app, reason);
            cookies[++nextCookie] = {app, reason};
            if (delay)
                delayed.emplace(call, nextCookie);
            else
                call.reply(nextCookie);
        });
        object.addMethod("UnInhibit", "u", "", [this](MethodCall &call) {
            uint32_t cookie = 0;
            call.read(cookie);
            cookies.erase(cookie);
            call.reply();
        });
        object.publish();
        EXPECT_TRUE(connection->requestName("org.freedesktop.ScreenSaver"));
    }
};

class PortalTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        stopFrontend();
        stopPortal();
    }

    // The portal service as main() runs it, on a connection of its own;
    // `saved` writes cutefish-services' settings file first.
    void startPortal(std::optional<bool> saved = std::nullopt)
    {
        const std::string config = directory.path() + "/services.conf";
        if (saved)
            ASSERT_TRUE(base::file::writeAtomically(config, std::string("[Appearance]\nDarkMode=")
                                                                    + (*saved ? "true" : "false") + "\n"));
        portalBus = openConnection();
        ASSERT_TRUE(portalBus);
        settings = std::make_unique<SettingsPortal>(portalBus.get(), config);
        inhibit = std::make_unique<InhibitPortal>(portalBus.get());
        fileChooser = std::make_unique<FileChooserPortal>(portalBus.get());
        appChooser = std::make_unique<AppChooserPortal>(portalBus.get());
        screenCast = std::make_unique<ScreenCastPortal>(portalBus.get());
        ASSERT_TRUE(settings->publish() && inhibit->publish() && fileChooser->publish() && appChooser->publish()
                    && screenCast->publish());
        // The previous test's connection may still be leaving the bus.
        ASSERT_TRUE(runUntil([&] { return portalBus->requestName(kService); }));
        runFor(20ms);
    }

    void stopPortal()
    {
        screenCast.reset();
        appChooser.reset();
        fileChooser.reset();
        inhibit.reset();
        settings.reset();
        portalBus.reset();
        runFor(10ms);
    }

    std::string startFrontend(const std::string &preferred)
    {
        const std::string configDirectory = directory.path() + "/xdg-desktop-portal";
        EXPECT_TRUE(base::file::writeAtomically(configDirectory + "/cutefish-portals.conf",
                                                "[preferred]\ndefault=none;\n" + preferred));
        std::vector<std::string> environment;
        for (char **variable = environ; *variable; ++variable) {
            const std::string entry = *variable;
            if (entry.rfind("XDG_CONFIG_HOME=", 0) && entry.rfind("XDG_CURRENT_DESKTOP=", 0)
                && entry.rfind("XDG_DESKTOP_PORTAL_DIR=", 0))
                environment.push_back(entry);
        }
        environment.push_back("XDG_CONFIG_HOME=" + directory.path());
        environment.push_back("XDG_CURRENT_DESKTOP=Cutefish");
        environment.push_back(std::string("XDG_DESKTOP_PORTAL_DIR=") + PORTAL_DATA_DIR);
        frontend = std::make_unique<base::Process>(g_loop);
        frontend->setEnvironment(environment);
        EXPECT_TRUE(frontend->start(kFrontend));
        const std::string service = "org.freedesktop.portal.Desktop";
        EXPECT_TRUE(runUntil([&] { return client.owned(service); }, 10s));
        return service;
    }

    void stopFrontend()
    {
        if (!frontend)
            return;
        frontend->terminate();
        frontend->waitForFinished(5s);
        frontend.reset();
    }

    uint32_t read(const std::string &service = kService, const std::string &interface = kSettings,
                  const std::string &method = "Read")
    {
        const Reply reply =
                client.callService(service, kPath, interface, method, kNamespace, std::string("color-scheme"));
        EXPECT_EQ(reply.message().signature(), "v") << reply.error().message;
        const std::optional<Variant> value = reply.value<Variant>();
        EXPECT_TRUE(value && value->signature() == "u");
        return value ? value->value<uint32_t>() : 0;
    }

    std::vector<base::dbus::Message> settingChanges()
    {
        base::dbus::MatchRule rule;
        rule.interface = kSettings;
        rule.member = "SettingChanged";
        events.clear();
        subscriptions.push_back(client.connection->subscribe(
                rule, [this](const base::dbus::Message &message) { events.push_back(message); }));
        // Behind the match on the same connection, so the bus has it.
        client.callService("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetId");
        return events;
    }

    Reply fileRequest(const std::string &method = "OpenFile", const VariantMap &options = {},
                      const std::string &handle = kRequest + "chooser")
    {
        return client.call("org.freedesktop.impl.portal.FileChooser", method, ObjectPath {handle},
                           std::string("org.example.Editor"), std::string(), std::string("Choose a file"), options);
    }

    base::file::TemporaryDirectory directory {"/tmp", "cutefish-portal-test"};
    Client client;
    std::unique_ptr<Connection> portalBus;
    std::unique_ptr<SettingsPortal> settings;
    std::unique_ptr<InhibitPortal> inhibit;
    std::unique_ptr<FileChooserPortal> fileChooser;
    std::unique_ptr<AppChooserPortal> appChooser;
    std::unique_ptr<ScreenCastPortal> screenCast;
    std::unique_ptr<base::Process> frontend;
    std::vector<base::dbus::Message> events;
    std::vector<base::dbus::Match> subscriptions;
};
