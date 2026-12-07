// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024 Droidian Project
// Copyright (C) 2024 Furi Labs
//
// Authors:
// Joaquin Philco <joaquinphilco@gmail.com>

#include "qrcodehandler.h"
#include "zxingreader.h"
#include <QProcess>
#include <QImage>
#include <cstdlib>
#include <iostream>
#include <QRegularExpression>
#include <QUrl>
#include <QDebug>
#include <QtDBus>
#include <QDBusConnection>
#include <QDBusMessage>

using ZXing::ReaderOptions;
using ZXing::ImageFormat;

QRegularExpression urlPattern(R"(^(?:http(s)?://)?[\w.-]+(?:\.[\w.-]+)+[\w\-._~:/?#[\]@!$&'()*+,;=]*$)");

QRCodeHandler::QRCodeHandler(QObject *parent) : QObject(parent) {
    const char* waylandDisplay = getenv("WAYLAND_DISPLAY");

    if (waylandDisplay == nullptr) {
        setenv("WAYLAND_DISPLAY", "wayland-0", 1);
        std::cout << "WAYLAND_DISPLAY was not set. It is now set to 'wayland-0'." << std::endl;
    } else {
        std::cout << "WAYLAND_DISPLAY is already set to '" << waylandDisplay << "'." << std::endl;
    }
}

static QString unescapeWifiQrField(const QString &input) {
    QString output;
    output.reserve(input.size());

    bool escaped = false;

    for (QChar ch : input) {
        if (escaped) {
            output.append(ch);
            escaped = false;
        } else if (ch == '\\') {
            escaped = true;
        } else {
            output.append(ch);
        }
    }

    if (escaped) {
        output.append('\\');
    }

    return output;
}

QString QRCodeHandler::parseQrString(const QString &qrString) {
    // URL check
    if (urlPattern.match(qrString).hasMatch()) {
        return QString("URL");
    }

    // WiFi check
    if (qrString.startsWith("WIFI:", Qt::CaseInsensitive)) {
        return parseQrWifi(qrString);
    }

    // Other is treated as a text
    return QString("");

}

QString QRCodeHandler::parseQrWifi(const QString &qrString) {
    ssid.clear();
    protocol.clear();
    password.clear();
    hidden = false;

    // 1) split body on unescaped ';'
    QStringList segments;
    QString current;
    bool escaped = false;

    for (QChar ch : qrString.mid(5)) {
        if (escaped) {
            current += '\\';
            current += ch;
            escaped = false;
        } else if (ch == '\\') {
            escaped = true;
        } else if (ch == ';') {
            segments << current;
            current.clear();
        } else {
            current += ch;
        }
    }

    if (escaped) {
        current += '\\';
    }

    if (!current.isEmpty()) {
        qDebug() << "No trailing ';' terminator, accepting last segment:" << current;
        segments << current;
    }

    // 2) map segments to known keys, any order
    static const QSet<QString> knownKeys = {"T", "S", "P", "H", "E", "A", "I", "PH2", "R", "K"};
    QHash<QString, QString> fields;
    QString lastKey;

    for (const QString &segment : segments) {
        if (segment.isEmpty()) {
            continue; // the final ";;"
        }

        int colon = segment.indexOf(':');
        QString key = colon > 0 ? segment.left(colon).toUpper() : QString();

        if (knownKeys.contains(key) && !fields.contains(key)) {
            fields[key] = segment.mid(colon + 1);
            lastKey = key;
            qDebug() << "Found WiFi field:" << key << "=" << fields[key];
        } else if (!lastKey.isEmpty()) {
            // unescaped ';' inside the previous value, e.g. P:abc;def
            fields[lastKey] += ';' + segment;
            qDebug() << "Unrecognized segment" << segment << "-> appended to" << lastKey
                     << "=" << fields[lastKey];
        } else {
            qDebug() << "Ignoring segment before any known key:" << segment;
        }
    }

    // 3) unescape and strip optional surrounding quotes
    auto clean = [](const QString &raw) {
        QString v = unescapeWifiQrField(raw);
        if (v.size() >= 2 && v.startsWith('"') && v.endsWith('"')) {
            v = v.mid(1, v.size() - 2);
        }
        return v;
    };

    QString parsedSsid = clean(fields.value("S"));
    QString parsedProtocol = unescapeWifiQrField(fields.value("T")).toUpper();
    QString parsedPassword = clean(fields.value("P"));
    QString parsedHidden = unescapeWifiQrField(fields.value("H")).toLower();

    qDebug() << "Parsed WiFi -> SSID:" << parsedSsid
             << "T:" << (parsedProtocol.isEmpty() ? "(none)" : parsedProtocol)
             << "P:" << (parsedPassword.isEmpty() ? "(none)" : "(set)")
             << "H:" << (parsedHidden.isEmpty() ? "(none)" : parsedHidden);

    if (parsedSsid.isEmpty()) {
        qDebug() << "Invalid WiFi QR string, missing SSID:" << qrString;
        return QString("");
    }

    if (fields.contains("E")) {
        qDebug() << "Enterprise (EAP) QR detected, not supported:" << fields.value("E");
    }

    ssid = parsedSsid;
    protocol = parsedProtocol;
    password = parsedPassword;
    hidden = (parsedHidden == "true");

    return QString("WIFI");
}

void QRCodeHandler::openUrlInFirefox(const QString &url) {
    QString mutableUrl = url;

    if (!mutableUrl.startsWith("http://") && !mutableUrl.startsWith("https://")) {
        mutableUrl.prepend("http://");
    }
    QProcess::startDetached("xdg-open", QStringList() << mutableUrl);
}

void QRCodeHandler::connectToWifi() {
    QDBusInterface wifiEnabled("org.freedesktop.NetworkManager",
                               "/org/freedesktop/NetworkManager",
                               "org.freedesktop.DBus.Properties",
                               QDBusConnection::systemBus());

    if (!wifiEnabled.isValid()) {
        qWarning() << "Failed to connect to dbus";
        return;
    }

    qDBusRegisterMetaType<Connection>();

    Connection connection;

    if (!QRCodeHandler::deactivateConnection()) {
        qWarning() << "Failed to deactivate connection";
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return;
    }

    if (!QRCodeHandler::forgetConnection()) {
        qWarning() << "Failed to forget connection";
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return;
    }

    // Enable WiFi by setting WirelessEnabled to true (RF kill switch)
    QDBusReply<void> reply = wifiEnabled.call("Set", "org.freedesktop.NetworkManager", "WirelessEnabled", QVariant::fromValue(QDBusVariant(QVariant(true))));

    if (!reply.isValid()) {
        qWarning() << "Failed to turn on wifi: " << reply.error().name() + " : " + reply.error().message();
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return;
    } else {
        qDebug() << "Successfully turned on wifi";
    }

    connection["connection"]["type"] = "802-11-wireless";
    connection["connection"]["uuid"] = QUuid::createUuid().toString().remove('{').remove('}');
    connection["connection"]["id"] = ssid;
    connection["connection"]["autoconnect-retries"] = -1;

    connection["802-11-wireless"]["ssid"] = ssid.toUtf8();
    connection["802-11-wireless"]["hidden"] = hidden;
    connection["802-11-wireless"]["mode"] = "infrastructure";

    const bool open = protocol == "NOPASS" || password.isEmpty();

    if (open) {
        // Open network: no 802-11-wireless-security section at all.
        // (key-mgmt=none would mean static WEP to NetworkManager)
        qDebug() << "Security: open";
    } else if (protocol == "WEP") {
        connection["802-11-wireless-security"]["key-mgmt"] = "none";
        connection["802-11-wireless-security"]["auth-alg"] = "open";
        connection["802-11-wireless-security"]["wep-key-type"] = 1; // hex/ASCII key
        connection["802-11-wireless-security"]["wep-key0"] = password;
        qDebug() << "Security: WEP";
    } else if (protocol == "SAE" || protocol == "WPA3") {
        connection["802-11-wireless-security"]["key-mgmt"] = "sae";
        connection["802-11-wireless-security"]["psk"] = password;
        qDebug() << "Security: WPA3 (SAE)";
    } else {
        // WPA, WPA2, missing T, or anything unknown
        connection["802-11-wireless-security"]["key-mgmt"] = "wpa-psk";
        connection["802-11-wireless-security"]["auth-alg"] = "open";
        connection["802-11-wireless-security"]["psk"] = password;
        qDebug() << "Security: WPA/WPA2 (psk)";
    }

    connection["ipv4"]["method"] = "auto";
    connection["ipv4"]["dns-priority"] = 600;
    connection["ipv6"]["method"] = "ignore";

    QDBusInterface nmSettings("org.freedesktop.NetworkManager",
                              "/org/freedesktop/NetworkManager/Settings",
                              "org.freedesktop.NetworkManager.Settings",
                              QDBusConnection::systemBus());

    if (!nmSettings.isValid()) {
        qWarning() << "Failed to connect to dbus";
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return;
    }

    // Add the connection
    QDBusReply<QDBusObjectPath> result = nmSettings.call("AddConnection", QVariant::fromValue(connection));

    if (!result.isValid()) {
       qWarning() << "Error adding connection: " << result.error().name() << " : " << result.error().message();
    } else {
       qDebug() << "Added: " << result.value().path();
       qDebug() << "Connection added successfully";
    }

    accessPointAddedCalled = 0;
    QList<QString> devices = QRCodeHandler::getWiFiDevices();

    if (!devices.isEmpty()) {
        WiFiDevice = devices.at(0);
        QDBusConnection::systemBus().connect(
            "org.freedesktop.NetworkManager",
            WiFiDevice,
            "org.freedesktop.NetworkManager.Device.Wireless",
            "AccessPointAdded",
            this,
            SLOT(onAccessPointAdded(QDBusMessage))
        );
    }

    QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
}

bool QRCodeHandler::forgetConnection() {
    qDBusRegisterMetaType<Connection>();

    QDBusInterface nmSettings("org.freedesktop.NetworkManager",
                              "/org/freedesktop/NetworkManager/Settings",
                              "org.freedesktop.NetworkManager.Settings",
                              QDBusConnection::systemBus());

    if (!nmSettings.isValid()) {
        qWarning() << "Failed to connect to dbus";
        return false;
    }

    QDBusReply<QList<QDBusObjectPath>> reply = nmSettings.call("ListConnections");

    if (!reply.isValid()) {
        qWarning() << "Failed to list connections" << reply.error().message();
        return false;
    }

    QList<QDBusObjectPath> connectionsPaths = reply.value();
    bool ssidFound = false;

    for (const QDBusObjectPath &path: connectionsPaths) {
        QDBusInterface connectionSettings("org.freedesktop.NetworkManager",
                                          path.path(),
                                          "org.freedesktop.NetworkManager.Settings.Connection",
                                          QDBusConnection::systemBus());

        if (!connectionSettings.isValid()) {
            qWarning() << "Failed to connect to dbus";
            return false;
        }

        QDBusReply<Connection> settingsReply = connectionSettings.call("GetSettings");
        if (!settingsReply.isValid()) {
            qWarning() << "Failed to get settings for connection:" << path.path();
            continue;
        }

        QMap<QString, QVariantMap> settings = settingsReply.value();
        QString type = settings["connection"]["type"].toString();

        if (type == "802-11-wireless") {
            QString connectionSsid = settings["802-11-wireless"]["ssid"].toString();

            if (connectionSsid == ssid) {
                ssidFound = true;
                QDBusReply<void> deleteReply = connectionSettings.call("Delete");

                if (!deleteReply.isValid()) {
                    qWarning() << "Failed to delete connection:" << path.path();
                    return false;
                } else {
                    qDebug() << "Successfully deleted connection with SSID:" << ssid;
                    // break; not sure if this is a good idea ??
                }
            }
        }
    }

    if (!ssidFound) {
        qDebug() << "SSID not found in the list of connections. Proceeding.";
    }

    QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
    return true;
}

bool QRCodeHandler::deactivateConnection() {
    QDBusInterface nmProperties("org.freedesktop.NetworkManager",
                                "/org/freedesktop/NetworkManager",
                                "org.freedesktop.DBus.Properties",
                                QDBusConnection::systemBus());

    if (!nmProperties.isValid()) {
        qWarning() << "Failed to connect to dbus";
        return false;
    }

    QDBusInterface nmInterface("org.freedesktop.NetworkManager",
                               "/org/freedesktop/NetworkManager",
                               "org.freedesktop.NetworkManager",
                               QDBusConnection::systemBus());

    if (!nmInterface.isValid()) {
        qWarning() << "Failed to connect to dbus";
        return false;
    }

    QDBusMessage reply = nmProperties.call("Get", "org.freedesktop.NetworkManager", "ActiveConnections");

    if (reply.type() != QDBusMessage::ReplyMessage) {
        qWarning() << "DBus query failed! reply.type() != QDBusMessage::ReplyMessage";
        return false;
    }

    QList<QVariant> outArgs = reply.arguments();
    QVariant first = outArgs.at(0);
    QDBusVariant dbvFirst = first.value<QDBusVariant>();
    QVariant vFirst = dbvFirst.variant();
    QDBusArgument dbusArgs = vFirst.value<QDBusArgument>();

    QDBusObjectPath objPath;
    bool deactivated = false;

    dbusArgs.beginArray();
    while (!dbusArgs.atEnd()) {
        dbusArgs >> objPath;
        qDebug() <<"Active connection path is: "<< objPath.path();

        QDBusInterface activeConnectionProperties("org.freedesktop.NetworkManager",
                                                  objPath.path(),
                                                  "org.freedesktop.DBus.Properties",
                                                  QDBusConnection::systemBus());

        if (!activeConnectionProperties.isValid()) {
            qWarning() << "Failed to connect to dbus";
            return false;
        }

        QDBusReply<QVariant> reply = activeConnectionProperties.call("Get", "org.freedesktop.NetworkManager.Connection.Active", "Type");

        if (!reply.isValid()) {
            qDebug() << "Failed to retrieve active connection type. Error:" << reply.error().message();
        } else {
            QString activeType = reply.value().toString();
            qDebug() << "Active connection type is: " << activeType;

            if (activeType == "802-11-wireless")  {
                QDBusReply<void> deactivateReply = nmInterface.call("DeactivateConnection", QVariant::fromValue(objPath));

                if (!deactivateReply.isValid()) {
                    qWarning() << "Failed to deactivate path: " << objPath.path() << " " << deactivateReply.error().name() << " : " << reply.error().message();
                    QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
                    return false;
                } else {
                    qDebug() << "Deactivated path: " << objPath.path() << " successfully";
                    deactivated = true;
                }
            }
        }
    }

    if (!deactivated) {
        qDebug() << "No wireless connection was deactivated. Proceeding.";
    }

    dbusArgs.endArray();
    QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
    return true;
}

void QRCodeHandler::onAccessPointAdded(const QDBusMessage &message) {
    Q_UNUSED(message);

    if (++accessPointAddedCalled > 1) {
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return;
    }

    if (!QRCodeHandler::scanWiFiAccessPoints()) {
        qWarning() << "Failed to get signal strength"; // ither failed or signal strength is 0
    }

    QDBusConnection::systemBus().disconnect(
        "org.freedesktop.NetworkManager",
        WiFiDevice,
        "org.freedesktop.NetworkManager.Device.Wireless",
        "AccessPointAdded",
        this,
        SLOT(onAccessPointAdded(QDBusMessage))
    );

    QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
}

quint8 QRCodeHandler::getSignalStrength(const QString &ap) {
    QDBusInterface device("org.freedesktop.NetworkManager",
                          ap,
                          "org.freedesktop.NetworkManager.AccessPoint",
                          QDBusConnection::systemBus());

    if (!device.isValid()) {
        qWarning() << "Failed to connect to dbus";
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return 0;
    }

    QVariant getStrength = device.property("Strength");

    if (!getStrength.isValid()) {
        qWarning() << "Failed to connect to dbus";
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return 0;
    }

    quint8 strength = getStrength.toUInt();
    qDebug() << "Strength: " << strength;

    QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
    return strength;
}

QList<QString> QRCodeHandler::getWiFiDevices() {
    QDBusInterface nmInterface("org.freedesktop.NetworkManager",
                               "/org/freedesktop/NetworkManager",
                               "org.freedesktop.NetworkManager",
                               QDBusConnection::systemBus());

    if (!nmInterface.isValid()) {
        qWarning() << "Failed to connect to dbus";
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return QList<QString>();
    }

    QDBusReply<QList<QDBusObjectPath>> reply = nmInterface.call("GetDevices");
    if (!reply.isValid()) {
        qWarning() << "Failed to get devices";
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return QList<QString>();
    }

    QList<QString> devices;
    for (const QDBusObjectPath &path: reply.value()) {
        QDBusInterface device("org.freedesktop.NetworkManager",
                              path.path(),
                              "org.freedesktop.NetworkManager.Device",
                              QDBusConnection::systemBus());

        QVariant deviceType = device.property("DeviceType");

        if (!deviceType.isValid()) {
            continue;
        } else if (deviceType.toUInt() == 2) {
            devices.append(path.path());
        }
    }

    QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
    return devices;
}

bool QRCodeHandler::scanWiFiAccessPoints() {
    QList<QString> WiFiDevices = QRCodeHandler::getWiFiDevices();

    if (!WiFiDevices.isEmpty()) {
        QString device = WiFiDevices.at(0);

        QDBusInterface WiFi("org.freedesktop.NetworkManager",
                            device,
                            "org.freedesktop.NetworkManager.Device.Wireless",
                            QDBusConnection::systemBus());

        QDBusReply<QList<QDBusObjectPath>> ap = WiFi.call("GetAllAccessPoints");

        if (!ap.isValid()) {
            qWarning() << "Failed to get Access Points";
            QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
            return false;
        }

        for (const QDBusObjectPath &apPath: ap.value()) {
            QDBusInterface apInterface("org.freedesktop.NetworkManager",
                                       apPath.path(),
                                       "org.freedesktop.NetworkManager.AccessPoint",
                                       QDBusConnection::systemBus());

            QVariant reply = apInterface.property("Ssid");
            qDebug() << "Access Point: " << apPath.path();

            if (reply.isValid()) {
                QString apSsid = QString::fromUtf8(reply.toByteArray());

                if (apSsid == ssid) {
                    qDebug() << "Access Point Ssid: " << apSsid;
                    getSignalStrength(apPath.path());
                    return true;
                }

            } else {
                qWarning() << "Failed to get SSID of Access Point: " << apPath.path();
                QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
                return false;
            }
        }
    }

    QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
    return false;
}

quint8 QRCodeHandler::scanWiFiAccessPointsForSignalStrength() {
    QList<QString> WiFiDevices = QRCodeHandler::getWiFiDevices();

    if (!WiFiDevices.isEmpty()) {
        QString device = WiFiDevices.at(0);

        QDBusInterface WiFi("org.freedesktop.NetworkManager",
                            device,
                            "org.freedesktop.NetworkManager.Device.Wireless",
                            QDBusConnection::systemBus());

        QDBusReply<QList<QDBusObjectPath>> ap = WiFi.call("GetAllAccessPoints");

        if (!ap.isValid()) {
            qWarning() << "Failed to get Access Points";
            QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
            return 0;
        }

        for (const QDBusObjectPath &apPath: ap.value()) {
            QDBusInterface apInterface("org.freedesktop.NetworkManager",
                                       apPath.path(),
                                       "org.freedesktop.NetworkManager.AccessPoint",
                                       QDBusConnection::systemBus());

            QVariant reply = apInterface.property("Ssid");
            qDebug() << "Access Point: " << apPath.path();

            if (reply.isValid()) {
                QString apSsid = QString::fromUtf8(reply.toByteArray());

                if (apSsid == ssid) {
                    qDebug() << "Access Point Ssid: " << apSsid;

                    return getSignalStrength(apPath.path());
                }

            } else {
                qWarning() << "Failed to get SSID of Access Point: " << apPath.path();
                QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
                return 0;
            }
        }
    }

    QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
    return 0;
}

bool QRCodeHandler::getWiFiEnabled() {
    QDBusInterface wifi("org.freedesktop.NetworkManager",
                        "/org/freedesktop/NetworkManager",
                        "org.freedesktop.NetworkManager",
                        QDBusConnection::systemBus());

    if (!wifi.isValid()) {
        qWarning() << "Failed to connect to dbus";
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return false;
    }

    QVariant reply = wifi.property("WirelessEnabled");

    if (!reply.isValid()) {
        qWarning() << "Failed to get WirelessEnabled";
        QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
        return false;
    }

    bool enabled = reply.toBool();

    QDBusConnection::systemBus().disconnectFromBus(QDBusConnection::systemBus().name());
    return enabled;
}

QString QRCodeHandler::getSignalStrengthIcon() {
    if (!getWiFiEnabled()) {
        return OFFLINE_SIGNAL;
    }

    if (hidden) {
        return GOOD_SIGNAL; // There is no hidden signal icon, so for now we will return GOOD_SIGNAL
    }

    quint8 strength = scanWiFiAccessPointsForSignalStrength();

    if (strength <= 0)
        return NO_ROUTE_SIGNAL;
    else if (strength < 20)
        return NONE_SIGNAL;
    else if (strength < 40)
        return WEAK_SIGNAL;
    else if (strength < 50)
        return OK_SIGNAL;
    else if (strength < 80)
        return GOOD_SIGNAL;
    else
        return EXCELLENT_SIGNAL;
}

QString QRCodeHandler::getWifiId() {
    return ssid;
}

ZXing::ImageFormat QRCodeHandler::getImageFormatFromQImage(const QImage& img) {
    switch (img.format()) {
        case QImage::Format_ARGB32:
        case QImage::Format_RGB32:
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
            return ZXing::ImageFormat::BGRA;
#else
            return ZXing::ImageFormat::ARGB;
#endif
        case QImage::Format_RGB888:
            return ZXing::ImageFormat::RGB;
#if QT_VERSION >= QT_VERSION_CHECK(5, 5, 0)
        case QImage::Format_RGBX8888:
        case QImage::Format_RGBA8888:
            return ZXing::ImageFormat::RGBA;
#endif
#if QT_VERSION >= QT_VERSION_CHECK(5, 13, 0)
        case QImage::Format_Grayscale8:
            return ZXing::ImageFormat::Lum;
#endif
        default:
            return ZXing::ImageFormat::None;
    }
}

QVariantMap QRCodeHandler::constructResultMap(const ZXingQt::Result &result, const QImage &image, QVariantMap resultMap) {
    resultMap["text"] = result.text();
    resultMap["isValid"] = result.isValid();

    QVariantMap positionMap;
    positionMap["topLeft"] = QVariantMap{
        {"x", result.position().topLeft().x()},
        {"y", result.position().topLeft().y()}
    };
    positionMap["topRight"] = QVariantMap{
        {"x", result.position().topRight().x()},
        {"y", result.position().topRight().y()}
    };
    positionMap["bottomRight"] = QVariantMap{
        {"x", result.position().bottomRight().x()},
        {"y", result.position().bottomRight().y()}
    };
    positionMap["bottomLeft"] = QVariantMap{
        {"x", result.position().bottomLeft().x()},
        {"y", result.position().bottomLeft().y()}
    };

    resultMap["position"] = positionMap;
    resultMap["readWidth"] = image.width();
    resultMap["readHeight"] = image.height();
    return resultMap;
}

QVariant QRCodeHandler::scanImage(const QImage image) {
    QVariantMap resultMap;

    QImage grayImage = image.convertToFormat(QImage::Format_Grayscale8);

    ReaderOptions opts;
    opts.setMaxNumberOfSymbols(1);

    ZXingQt::Result qResult = ZXingQt::ReadBarcode(grayImage, opts);

    resultMap = constructResultMap(qResult, grayImage, resultMap);

    return resultMap;
}

QVariant QRCodeHandler::scanImageURL(const QString &currUrl) {
    QVariantMap resultMap;
    QString filePath = currUrl;
    int colonIndex = filePath.indexOf(':');

    if (colonIndex != -1) {
        filePath.remove(0, colonIndex + 1);
    }

    QImage image;

    if (!image.load(filePath)) {
        qDebug() << "Failed to load image from" << filePath;
        resultMap["text"] = "";
        resultMap["isValid"] = false;
        resultMap["position"] = QVariantMap();
        return resultMap;
    }

    ReaderOptions opts;
    opts.setMaxNumberOfSymbols(1);

    ZXingQt::Result qResult = ZXingQt::ReadBarcode(image, opts);

    resultMap = constructResultMap(qResult, image, resultMap);

    return resultMap;
}
