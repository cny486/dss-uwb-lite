#pragma once

#include <QObject>
#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkReply>
#include <QUrl>
#include <QUrlQuery>

class QNetworkAccessManager;

// UI-side wrapper for the common 1220 telemetry API. It is intentionally
// independent from the local-backend and cloud-gateway TCP clients, so the UI
// can query the same database in either operating mode and future team tools
// can reuse the exact HTTP contract.
class TelemetryApiClient final : public QObject {
  Q_OBJECT
public:
  explicit TelemetryApiClient(QObject* parent = nullptr);

  void setBaseUrl(const QUrl& url);
  QUrl baseUrl() const { return base_url_; }
  void setApiKey(const QString& key) { api_key_ = key; }

  QNetworkReply* health();
  QNetworkReply* listSensors(const QUrlQuery& query = {});
  QNetworkReply* getSensor(const QString& uuid);
  QNetworkReply* listConnections(const QString& uuid, int limit = 200);
  QNetworkReply* listEvents(const QString& uuid, int limit = 200);
  QNetworkReply* uploadEvents(const QJsonArray& events);

private:
  QNetworkReply* get(const QString& path, const QUrlQuery& query = {});
  QNetworkReply* post(const QString& path, const QJsonObject& body);
  QNetworkRequest request(const QString& path, const QUrlQuery& query = {}) const;

  QNetworkAccessManager* manager_ = nullptr;
  QUrl base_url_ = QUrl(QStringLiteral("http://111.229.149.41"));
  QString api_key_;
};
