// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "portaltest.h"

using Strings = std::vector<std::string>;

static const std::string kAppChooser = "org.freedesktop.impl.portal.AppChooser";

// File Manager's application chooser on org.cutefish.FileChooser;
// ChooseApplication waits without a reply unless given an answer.
struct ApplicationChooserService
{
    std::unique_ptr<Connection> connection = openConnection();
    base::dbus::Object object {connection.get(), "/org/cutefish/FileChooser", "org.cutefish.FileChooser"};
    std::optional<std::string> answer;
    std::vector<std::pair<std::string, Strings>> calls;
    std::vector<MethodCall> pending;

    explicit ApplicationChooserService(std::optional<std::string> reply = std::nullopt)
        : answer(std::move(reply))
    {
        object.addMethod("ChooseApplication", "ss", "s", [this](MethodCall &call) {
            std::string id;
            std::string payload;
            call.read(id, payload);
            calls.push_back({"ChooseApplication", {id, payload}});
            if (answer)
                call.reply(*answer);
            else
                pending.push_back(call);
        });
        object.addMethod("UpdateChoices", "sas", "", [this](MethodCall &call) {
            std::string id;
            Strings choices;
            call.read(id, choices);
            choices.insert(choices.begin(), id);
            calls.push_back({"UpdateChoices", choices});
            call.reply();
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
};

class AppChooserTest : public PortalTest
{
protected:
    void SetUp() override { startPortal(); }

    base::dbus::PendingCall chooseAsync(std::optional<Reply> &reply, const std::string &name,
                                        const VariantMap &options = {})
    {
        return client.callAsync(reply, kService, kPath, kAppChooser, "ChooseApplication",
                                ObjectPath {kRequest + name}, std::string("org.example.Browser"),
                                std::string("wayland:parent"), Strings {"org.example.Viewer", "org.example.Editor"},
                                options);
    }

    std::pair<uint32_t, VariantMap> choose(const std::string &name, const VariantMap &options = {})
    {
        std::optional<Reply> reply;
        base::dbus::PendingCall pending = chooseAsync(reply, name, options);
        EXPECT_TRUE(runUntil([&] { return reply.has_value(); }));
        uint32_t response = 9;
        VariantMap results;
        if (reply)
            EXPECT_TRUE(reply->read(response, results)) << reply->error().message;
        return {response, results};
    }
};

TEST_F(AppChooserTest, PrefersTheFreshChooserInputToken)
{
    ApplicationChooserService chooser(R"({"response":0,"choice":"org.example.Editor","activation_token":"click"})");
    const auto [response, results] = choose("activate");
    ASSERT_EQ(response, 0u);
    EXPECT_EQ(results.at("activation_token"), Variant(std::string("click")));

    const auto [secondResponse, secondResults] = choose("again", {{"activation_token", Variant(std::string("old"))}});
    ASSERT_EQ(secondResponse, 0u);
    EXPECT_EQ(secondResults.at("activation_token"), Variant(std::string("click")));
}

TEST_F(AppChooserTest, ForwardsTheRequestAndAnswersTheChoice)
{
    ApplicationChooserService chooser(R"({"response": 0, "choice": "org.example.Editor"})");
    const auto [response, results] = choose(
            "pick", {{"content_type", Variant(std::string("application/x-example"))},
                     {"filename", Variant(std::string("example.bin"))},
                     {"last_choice", Variant(std::string("org.example.Viewer"))},
                     {"activation_token", Variant(std::string("token-1"))}});
    EXPECT_EQ(response, 0u);
    EXPECT_EQ(results.at("choice"), Variant(std::string("org.example.Editor")));
    EXPECT_EQ(results.at("activation_token"), Variant(std::string("token-1")));
    ASSERT_EQ(chooser.calls.size(), 1u);
    EXPECT_EQ(chooser.calls[0].second[0], kRequest + "pick");
    const base::json::Value payload = *base::json::Value::parse(chooser.calls[0].second[1]);
    EXPECT_EQ(payload["app_id"].toString(), "org.example.Browser");
    ASSERT_EQ(payload["choices"].size(), 2u);
    EXPECT_EQ(payload["choices"][1].toString(), "org.example.Editor");
    EXPECT_EQ(payload["content_type"].toString(), "application/x-example");
    EXPECT_EQ(payload["filename"].toString(), "example.bin");
    EXPECT_EQ(payload["last_choice"].toString(), "org.example.Viewer");
    EXPECT_EQ(payload["parent_window"].toString(), "wayland:parent");
    EXPECT_TRUE(payload["modal"].toBool());
    EXPECT_EQ(appChooser->version(), 2u);
}

TEST_F(AppChooserTest, AChoiceNeverOfferedFails)
{
    ApplicationChooserService chooser(R"({"response": 0, "choice": "org.example.Other"})");
    const auto [response, results] = choose("other");
    EXPECT_EQ(response, 2u);
    EXPECT_TRUE(results.empty());
}

TEST_F(AppChooserTest, CancelledAndMalformedAnswers)
{
    {
        ApplicationChooserService chooser(R"({"response": 1})");
        EXPECT_EQ(choose("cancel").first, 1u);
    }
    runFor(10ms);
    {
        ApplicationChooserService chooser("not json");
        EXPECT_EQ(choose("broken").first, 2u);
    }
}

TEST_F(AppChooserTest, WithoutFileManager)
{
    const auto [response, results] = choose("alone");
    EXPECT_EQ(response, 2u);
    EXPECT_TRUE(results.empty());
}

TEST_F(AppChooserTest, UpdatedChoicesReachTheDialogAndCount)
{
    ApplicationChooserService chooser;
    std::optional<Reply> reply;
    base::dbus::PendingCall pending = chooseAsync(reply, "update");
    ASSERT_TRUE(runUntil([&] { return !chooser.pending.empty(); }));
    const Strings updated {"org.example.Viewer", "org.example.Installed"};
    EXPECT_FALSE(client.call(kAppChooser, "UpdateChoices", ObjectPath {kRequest + "update"}, updated).isError());
    ASSERT_TRUE(runUntil([&] { return chooser.calls.size() == 2; }));
    EXPECT_EQ(chooser.calls[1].first, "UpdateChoices");
    EXPECT_EQ(chooser.calls[1].second, (Strings {kRequest + "update", "org.example.Viewer", "org.example.Installed"}));
    chooser.pending[0].reply(std::string(R"({"response": 0, "choice": "org.example.Installed"})"));
    ASSERT_TRUE(runUntil([&] { return reply.has_value(); }));
    uint32_t response = 9;
    VariantMap results;
    ASSERT_TRUE(reply->read(response, results));
    EXPECT_EQ(response, 0u);
    EXPECT_EQ(results.at("choice"), Variant(std::string("org.example.Installed")));
}

TEST_F(AppChooserTest, CloseDismissesTheDialog)
{
    ApplicationChooserService chooser;
    std::optional<Reply> reply;
    base::dbus::PendingCall pending = chooseAsync(reply, "close");
    ASSERT_TRUE(runUntil([&] { return !chooser.pending.empty(); }));
    EXPECT_FALSE(client.callAt(kRequest + "close", "org.freedesktop.impl.portal.Request", "Close").isError());
    ASSERT_TRUE(runUntil([&] { return reply && chooser.calls.size() == 2; }));
    uint32_t response = 9;
    VariantMap results;
    ASSERT_TRUE(reply->read(response, results));
    EXPECT_EQ(response, 1u);
    EXPECT_EQ(chooser.calls[1].first, "Close");
    EXPECT_EQ(chooser.calls[1].second, Strings {kRequest + "close"});
    runFor(10ms);
    EXPECT_TRUE(client.callAt(kRequest + "close", "org.freedesktop.impl.portal.Request", "Close").isError());
    chooser.pending[0].reply(std::string(R"({"response": 1})"));
    EXPECT_EQ(read(), 2u);
}

TEST_F(AppChooserTest, FrontendOffersOpenUri)
{
    if (access(kFrontend.c_str(), X_OK) != 0)
        GTEST_SKIP() << "xdg-desktop-portal frontend is not installed";
    const std::string service = startFrontend("org.freedesktop.impl.portal.AppChooser=cutefish;\n");
    const Reply reply = client.callService(service, kPath, "org.freedesktop.DBus.Properties", "Get",
                                           std::string("org.freedesktop.portal.OpenURI"), std::string("version"));
    EXPECT_FALSE(reply.isError()) << reply.error().message;
}
