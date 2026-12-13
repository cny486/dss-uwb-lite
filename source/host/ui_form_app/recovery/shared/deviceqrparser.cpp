#include "deviceqrparser.h"

#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>

namespace {
const QRegularExpression kSuffixPattern(QStringLiteral("^[0-9A-Fa-f]{6}$"));
const QRegularExpression kModernPattern(
    QStringLiteral("^dss-(?:[A-Za-z0-9]+-)+([0-9A-Fa-f]{6})$"),
    QRegularExpression::CaseInsensitiveOption);

DeviceQrCode parseDeviceText(const QString &value)
{
    const QString display = value.trimmed();
    if (kSuffixPattern.match(display).hasMatch()) {
        return {display.toUpper(), display.toUpper()};
    }

    const QRegularExpressionMatch modern = kModernPattern.match(display);
    if (modern.hasMatch()) {
        return {modern.captured(1).toUpper(), display};
    }
    return {};
}
}

DeviceQrCode parseDeviceQrCode(const QString &raw)
{
    const QString text = raw.trimmed();
    if (text.isEmpty()) {
        return {};
    }

    const QString prefix = QStringLiteral("DSSDEVICE:v1:");
    if (text.startsWith(prefix, Qt::CaseInsensitive)) {
        return parseDeviceText(text.mid(prefix.size()));
    }

    const QUrl url(text);
    if (url.isValid()) {
        const QString uuid = QUrlQuery(url).queryItemValue(QStringLiteral("uuid"));
        if (!uuid.isEmpty()) {
            return parseDeviceText(uuid);
        }
    }

    return parseDeviceText(text);
}
