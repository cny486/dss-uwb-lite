#pragma once

#include <QString>
#include <QStringList>

class ApplicationManager;

class ShellController {
public:
  explicit ShellController(ApplicationManager& manager);

  int run();

private:
  ApplicationManager& manager_;
};