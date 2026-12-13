#include "TelemetryApiClient.h"

#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QUrlQuery>

TelemetryApiClient::TelemetryApiClient(QObject* parent)
    : QObject(parent), manager_(new QNetworkAccessManager(this)) {}

void TelemetryApiClient::setBaseUrl(const QUrl& url) {
  if (url.isValid() && !url.scheme().isEmpty() && !url.host().isEmpty()) base_url_ = url;
}

QNetworkRequest TelemetryApiClient::request(const QString& path, const QUrlQuery& query) const {
  QUrl url = base_url_.resolved(QUrl(path));
  if (!query.isEmpty()) url.setQuery(query);
  QNetworkRequest result(url);
  result.setHeader(QNetworkRequest::ContentTypeHeader,
                   QStringLiteral("application/json"));
  result.setRawHeader("Accept", "application/json");
  if (!api_key_.isEmpty()) result.setRawHeader("X-DSS-Telemetry-Key", api_key_.toUtf8());
  return result;
}

QNetworkReply* TelemetryApiClient::get(const QString& path, const QUrlQuery& query) {
  return manager_->get(request(path, query));
}

QNetworkReply* TelemetryApiClient::post(const QString& path, const QJsonObject& body) {
  const QByteArray bytes = QJsonDocument(body).toJson(QJsonDocument::Compact);
  return manager_->post(request(path), bytes);
}

QNetworkReply* TelemetryApiClient::health() {
  return get(QStringLiteral("/api/v1/telemetry/health"));
}

QNetworkReply* TelemetryApiClient::listSensors(const QUrlQuery& query) {
  return get(QStringLiteral("/api/v1/sensors"), query);
}

QNetworkReply* TelemetryApiClient::getSensor(const QString& uuid) {
  return get(QStringLiteral("/api/v1/sensors/") + QString::fromUtf8(QUrl::toPercentEncoding(uuid)));
}

QNetworkReply* TelemetryApiClient::listConnections(const QString& uuid, int limit) {
  QUrlQuery query;
  query.addQueryItem(QStringLiteral("limit"), QString::number(limit));
  return get(QStringLiteral("/api/v1/sensors/") + QString::fromUtf8(QUrl::toPercentEncoding(uuid)) +
             QStringLiteral("/connections"), query);
}

QNetworkReply* TelemetryApiClient::listEvents(const QString& uuid, int limit) {
  QUrlQuery query;
  query.addQueryItem(QStringLiteral("limit"), QString::number(limit));
  return get(QStringLiteral("/api/v1/sensors/") + QString::fromUtf8(QUrl::toPercentEncoding(uuid)) +
             QStringLiteral("/events"), query);
}

QNetworkReply* TelemetryApiClient::uploadEvents(const QJsonArray& events) {
  return post(QStringLiteral("/api/v1/telemetry/events"),
              QJsonObject{{QStringLiteral("schema"), QStringLiteral("dss.telemetry.batch.v1")},
                          {QStringLiteral("events"), events}});
}
