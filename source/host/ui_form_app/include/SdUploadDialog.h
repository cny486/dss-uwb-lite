#pragma once
#include <QDialog>
#include <QMap>
#include <QSet>
#include <QJsonArray>
#include <QStringList>
class QTableWidget;
class QLabel;
class QPushButton;
class QCloseEvent;

class SdUploadDialog : public QDialog {
  Q_OBJECT
public:
  explicit SdUploadDialog(QWidget* parent=nullptr);
  void resetStats();
  void updateStats(const QJsonArray& entries);

signals:
  void finishAllRequested();
  void closeRequested();
  void resendRequested(const QString& ip);
  void resendIncompleteRequested(const QStringList& ips);

protected:
  void closeEvent(QCloseEvent* event) override;

private:
  int ensureRow(const QString& ip);
  void removeRowForIp(const QString& ip);
  void updateRowAction(int row, const QString& ip, bool removable);
  QStringList incompleteTargets() const;
  void updateResendAllButtonState();
  void updateSummary();

private:
  QTableWidget* table_{};
  QLabel* summaryLabel_{};
  QPushButton* resendIncompleteBtn_{};
  QMap<QString,int> rowByIp_;
  QSet<QString> dismissedIps_;
  QMap<QString, QString> statusByIp_;
};
