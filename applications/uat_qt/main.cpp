#include "window.hpp"
#include "replay.hpp"
#include <QApplication>

int main(int argc,char** argv) {
  QApplication app(argc,argv);
  const auto args=app.arguments();
  if (args.size() == 6 && args[4] == "--replay") {
    UatReplay replay;
    if (!replay.open(args[1], args[2], args[3], args[5])) return 2;
    replay.show();
    return app.exec();
  }
  const bool missing=args.size()==5 && args[3]=="TAP" && args[4]=="--missing-state";
  if (!missing && args.size()!=4) return 2;
  UatWindow window(args[1],args[2],args[3],missing);
  window.show();
  return app.exec();
}
