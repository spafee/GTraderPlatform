#include "terminal_window.hpp"
#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <cerrno>
#include <QMessageBox>
#include <QStandardPaths>
#include <sys/stat.h>

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  QCoreApplication::setApplicationName("GTraderPlatform");
  QCommandLineParser parser;
  parser.setApplicationDescription("GTraderPlatform 离线交易终端");
  parser.addHelpOption();
  parser.addOption({"tenant", "模拟租户编号", "id", "1"});
  parser.addOption({"trader", "模拟交易员标识", "id", "Demo"});
  parser.process(app);
  const auto base=QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
  const auto directory=base+"/terminal";
  if (base.isEmpty() || !QDir().mkpath(base) ||
      (::mkdir(QFile::encodeName(directory).constData(),0700)!=0 && errno!=EEXIST)) {
    QMessageBox::critical(nullptr,"交易终端","无法准备模拟终端的本机数据目录。");
    return 1;
  }
  TerminalWindow window(parser.value("tenant"),parser.value("trader"),directory);
  window.show();
  return app.exec();
}
