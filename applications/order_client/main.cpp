#include "window.hpp"
#include <QApplication>

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  app.setApplicationName("GTraderDesk");
  app.setStyle("Fusion");
  OrderWindow window;
  app.setWindowIcon(window.windowIcon());
  window.show();
  return app.exec();
}
