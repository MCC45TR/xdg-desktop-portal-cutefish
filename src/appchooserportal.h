// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include "base/dbus.h"

#include <map>
#include <memory>
#include <string>

class AppChooserRequest;

// org.freedesktop.impl.portal.AppChooser: the session's file manager daemon
// shows the dialog, as it does the file chooser's.
class AppChooserPortal
{
public:
    explicit AppChooserPortal(cutefish::base::dbus::Connection *bus);
    ~AppChooserPortal();

    bool publish();

    uint32_t version() const { return 2; }

private:
    friend class AppChooserRequest;

    void choose(cutefish::base::dbus::MethodCall &call);
    void updateChoices(cutefish::base::dbus::MethodCall &call);
    // Destroys the request on the next loop turn.
    void deleteLater(AppChooserRequest *request);

    cutefish::base::dbus::Connection *m_bus;
    cutefish::base::dbus::Object m_object;
    std::map<AppChooserRequest *, std::unique_ptr<AppChooserRequest>> m_requests;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};
