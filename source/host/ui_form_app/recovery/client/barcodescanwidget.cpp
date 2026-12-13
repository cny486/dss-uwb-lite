#include "barcodescanwidget.h"

#include <QHBoxLayout>
#include <QLineEdit>
#include <QPushButton>

BarcodeScanWidget::BarcodeScanWidget(QWidget *parent) : QWidget(parent)
{
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);

    m_input = new QLineEdit(this);
    m_input->setClearButtonEnabled(true);
    auto *submitButton = new QPushButton(QStringLiteral("确认扫码"), this);
    submitButton->setProperty("variant", QStringLiteral("primary"));
    connect(m_input, &QLineEdit::returnPressed, this, &BarcodeScanWidget::submit);
    connect(submitButton, &QPushButton::clicked, this, &BarcodeScanWidget::submit);
    layout->addWidget(m_input, 1);
    layout->addWidget(submitButton);
}

void BarcodeScanWidget::setPlaceholderText(const QString &text)
{
    m_input->setPlaceholderText(text);
}

void BarcodeScanWidget::focusInput()
{
    m_input->setFocus();
}

QLineEdit *BarcodeScanWidget::lineEdit() const
{
    return m_input;
}

void BarcodeScanWidget::submit()
{
    const QString value = m_input->text().trimmed();
    if (value.isEmpty()) return;
    m_input->clear();
    emit rawScanned(value);
}
