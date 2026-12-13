#pragma once

#include <QWidget>
#include <QString>

class QLineEdit;

// Reusable keyboard-wedge/clipboard barcode entry control. Parsing remains the
// responsibility of the workflow that consumes the scanned value.
class BarcodeScanWidget : public QWidget {
    Q_OBJECT
public:
    explicit BarcodeScanWidget(QWidget *parent = nullptr);

    void setPlaceholderText(const QString &text);
    void focusInput();
    QLineEdit *lineEdit() const;

signals:
    void rawScanned(const QString &rawValue);

private:
    void submit();

    QLineEdit *m_input = nullptr;
};
