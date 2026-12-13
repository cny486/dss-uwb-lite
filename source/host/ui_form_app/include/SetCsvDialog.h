#pragma once

#include <QDialog>

class QDoubleSpinBox;
class QDateTimeEdit;
class QLineEdit;
class QPlainTextEdit;
class QRadioButton;

class SetCsvDialog : public QDialog {
public:
  explicit SetCsvDialog(QWidget* parent = nullptr);

private:
  void buildUi();
  void initDefaultValues();
  void onExportClicked();

  QStringList parseUuidOrder(bool* ok, QString* errMsg) const;

private:
  QDoubleSpinBox* srcXSpin_ = nullptr;
  QDoubleSpinBox* srcYSpin_ = nullptr;
  QDateTimeEdit* startEdit_ = nullptr;
  QDateTimeEdit* endEdit_ = nullptr;
  QPlainTextEdit* uuidEdit_ = nullptr;
  QLineEdit* spacingEdit_ = nullptr;
  QRadioButton* axisXRadio_ = nullptr;
  QRadioButton* axisYRadio_ = nullptr;
  QDoubleSpinBox* angleSpin_ = nullptr;
};
