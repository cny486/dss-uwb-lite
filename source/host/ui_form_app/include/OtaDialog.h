#pragma once
#include <QDialog>
#include <QMap>
#include <QSet>
class QTableWidget;
class QLabel;
class QPushButton;
class QProgressBar;

class OtaDialog : public QDialog {
  Q_OBJECT
public:
  explicit OtaDialog(QWidget* parent=nullptr);
  void resetSession();
  void setStaged(const QString& ip, bool staged);
  void ensureTarget(const QString& ip, const QString& display);
  void updateProgress(const QString& ip, int index, int total);
  void updateOverallProgress(int completedTargets, int totalTargets, int currentBatch, int totalBatches);
  void appendNote(const QString& ip, const QString& note);
  void setStatus(const QString& ip, const QString& status);

signals:
  void resendRequested(const QString& ip);
  void resendIncompleteRequested(const QStringList& ips);
  void burnCompletedRequested(const QStringList& ips);

private:
  int ensureRow(const QString& ip, const QString& display);
  QLabel* createResendLink(const QString& ip);
  QStringList incompleteTargets() const;
  QStringList completedTargets() const;
  void updateResendAllButtonState();

private:
  QLabel* summaryLabel_{};
  QProgressBar* summaryBar_{};
  QTableWidget* table_{};
  QPushButton* resendIncompleteBtn_{};
  QPushButton* burnCompletedBtn_{};
  QSet<QString> staged_;
  QSet<QString> finished_;
  QMap<QString,int> rowByIp_;
  QMap<QString,int> progressByIp_;
};
