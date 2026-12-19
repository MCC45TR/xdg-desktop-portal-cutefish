// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "appchooserportal.h"
#include "options.h"
#include "requestobject.h"

#include "base/json.h"
#include "base/logging.h"

#include <systemd/sd-bus.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <vector>

using namespace cutefish;
using base::dbus::MethodCall;
using base::dbus::Variant;
using base::dbus::VariantMap;
using base::json::Value;

static const std::string chooserService = "org.cutefish.FileChooser";
static const std::string chooserPath = "/org/cutefish/FileChooser";

static Value::Array choicesJson(const std::vector<std::string> &choices)
{
    Value::Array json;
    for (const std::string &choice : choices)
        json.push_back(choice);
    return json;
}

class AppChooserRequest
{
public:
    AppChooserRequest(AppChooserPortal *portal, const MethodCall &call, const std::string &path)
        : portal(portal)
        , bus(portal->m_bus)
        , call(call)
        , requester(call.message().sender())
        , path(path)
    {
    }

    bool exportObject()
    {
        object = exportRequest(bus, path, [this](MethodCall &close) { Close(close); });
        if (!object)
            return false;
        requesterWatch = watchRequester(bus, requester, [this] { finish(1); });
        return true;
    }

    void start(const std::string &payload)
    {
        base::dbus::Message open = bus->newMethodCall(chooserService, chooserPath, chooserService, "ChooseApplication");
        open.append(path, payload);
        sd_bus_message_set_auto_start(open.get(), 0);
        isOpen = true;
        pending = bus->callAsync(
                open,
                [this](const base::dbus::Reply &reply) {
                    isOpen = false;
                    const std::optional<std::string> result = reply.value<std::string>();
                    if (!result) {
                        CF_WARNING(base::LogCategory::defaultCategory())
                                << "File Manager application chooser failed:" << reply.error().message;
                        finish(2);
                        return;
                    }
                    readResult(*result);
                },
                std::chrono::milliseconds(INT_MAX));
    }

    void update(const std::vector<std::string> &newChoices)
    {
        choices = newChoices;
        if (!isOpen)
            return;
        base::dbus::Message message = bus->newMethodCall(chooserService, chooserPath, chooserService, "UpdateChoices");
        message.append(path, choices);
        sd_bus_message_set_auto_start(message.get(), 0);
        bus->send(message);
    }

    void finish(uint32_t response, const VariantMap &results = {})
    {
        if (finished)
            return;
        finished = true;
        if (isOpen) {
            base::dbus::Message close = bus->newMethodCall(chooserService, chooserPath, chooserService, "Close");
            close.append(path);
            sd_bus_message_set_auto_start(close.get(), 0);
            bus->send(close);
        }
        object.reset();
        call.reply(response, results);
        portal->deleteLater(this);
    }

    void Close(MethodCall &close)
    {
        if (close.message().sender() != requester) {
            close.replyError("org.freedesktop.DBus.Error.AccessDenied",
                             "Only the requesting service may close this dialog");
            return;
        }
        finish(1);
    }

private:
    void readResult(const std::string &result)
    {
        if (finished)
            return;
        const std::optional<Value> document = result.size() > 64 * 1024 ? std::nullopt : Value::parse(result);
        if (!document || !document->isObject()) {
            finish(2);
            return;
        }
        const Value &reply = *document;
        const Value &response = reply["response"];
        if (!response.isNumber() || response.toInt() != 0) {
            finish(response.isNumber() && response.toInt() == 1 ? 1 : 2);
            return;
        }
        const std::string choice = reply["choice"].toString();
        if (std::find(choices.begin(), choices.end(), choice) == choices.end()) {
            finish(2);
            return;
        }
        VariantMap results {{"choice", Variant(choice)}};
        // The caller's token may have expired while the chooser was open.
        const std::string chosenToken = reply["activation_token"].toString();
        if (!chosenToken.empty())
            activationToken = chosenToken;
        if (!activationToken.empty())
            results["activation_token"] = Variant(activationToken);
        finish(0, results);
    }

public:
    AppChooserPortal *portal;
    base::dbus::Connection *bus;
    MethodCall call;
    std::string requester;
    std::string path;
    std::unique_ptr<base::dbus::Object> object;
    base::dbus::NameWatch requesterWatch;
    base::dbus::PendingCall pending;
    std::vector<std::string> choices;
    std::string activationToken;
    bool isOpen = false;
    bool finished = false;
};

AppChooserPortal::AppChooserPortal(base::dbus::Connection *bus)
    : m_bus(bus)
    , m_object(bus, "/org/freedesktop/portal/desktop", "org.freedesktop.impl.portal.AppChooser")
{
    m_object.addProperty("version", [this] { return version(); });
    m_object.addMethod(
            "ChooseApplication", "ossasa{sv}", "ua{sv}", [this](MethodCall &call) { choose(call); },
            {{"handle", "appId", "parentWindow", "choices", "options"}, {"response", "results"}});
    m_object.addMethod(
            "UpdateChoices", "oas", "", [this](MethodCall &call) { updateChoices(call); },
            {{"handle", "choices"}, {}});
}

AppChooserPortal::~AppChooserPortal() = default;

bool AppChooserPortal::publish()
{
    return m_object.publish();
}

void AppChooserPortal::choose(MethodCall &call)
{
    base::dbus::ObjectPath handle;
    std::string appId;
    std::string parentWindow;
    std::vector<std::string> choices;
    VariantMap options;
    call.read(handle, appId, parentWindow, choices, options);

    auto owned = std::make_unique<AppChooserRequest>(this, call, handle.path);
    if (!owned->exportObject()) {
        call.reply(uint32_t(2), VariantMap());
        return;
    }
    AppChooserRequest *request = owned.get();
    m_requests.emplace(request, std::move(owned));
    request->choices = choices;
    request->activationToken = optionString(options, "activation_token");

    Value payload = Value::object();
    payload.insert("app_id", appId);
    payload.insert("choices", choicesJson(choices));
    payload.insert("content_type", optionString(options, "content_type"));
    payload.insert("filename", optionString(options, "filename"));
    payload.insert("last_choice", optionString(options, "last_choice"));
    payload.insert("modal", optionBool(options, "modal", true));
    payload.insert("parent_window", parentWindow);
    payload.insert("uri", optionString(options, "uri"));
    request->start(payload.serialize());
}

void AppChooserPortal::updateChoices(MethodCall &call)
{
    base::dbus::ObjectPath handle;
    std::vector<std::string> choices;
    call.read(handle, choices);
    for (const auto &[request, owned] : m_requests) {
        if (request->path == handle.path && request->requester == call.message().sender() && !request->finished) {
            request->update(choices);
            break;
        }
    }
    call.reply();
}

void AppChooserPortal::deleteLater(AppChooserRequest *request)
{
    later(m_alive, [this, request] { m_requests.erase(request); });
}
