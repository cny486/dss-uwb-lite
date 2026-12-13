#pragma once

#include <QString>
#include <QStringList>

struct ShellCommandResolution {
  QStringList args;
  QString localOutput;
  bool shouldExit = false;
  bool handled = true;
};

class ShellCommand {
public:
  enum class Mode {
    Normal,
    Test,
  };

  static ShellCommandResolution resolve(const QString& line, Mode* mode);
  static QString shellPrompt(Mode mode);
  static QString shellHelpText();
  static QString atCommandHelpText();
  static QString testModeHelpText();
  static int runSelfTest();
};