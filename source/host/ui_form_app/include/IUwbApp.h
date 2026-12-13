#pragma once

#include <QIcon>
#include <QObject>

class QWidget;

class IUwbApp {
public:
  virtual ~IUwbApp() = default;
  virtual QString appName() = 0;
  virtual QIcon appIcon() = 0;
  virtual QWidget* createView(QWidget* parent = nullptr) = 0;
  virtual void destroyView() = 0;
};

#define IUwbApp_iid "com.uwb.UwbApp/1.0"
Q_DECLARE_INTERFACE(IUwbApp, IUwbApp_iid)
