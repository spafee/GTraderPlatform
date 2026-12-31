#include "window.hpp"
#include <QApplication>
#include <QLabel>
#include <QLocalSocket>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTest>

QByteArray snapshot(const QString& dir) {
  QLocalSocket socket;
  socket.connectToServer(dir+"/orders.sock");
  if (!QTest::qWaitFor([&]{return socket.canReadLine();},3000)) return {};
  return socket.readAll();
}

// Optional cross-process fixture. Only this test process consumes barrier
// files. The browser cannot request a command through the read-only socket.
bool check(const QString& dir,const QString& vendor,const QString& barrier,bool missing=false) {
  UatWindow window(dir,"qt-check",vendor,missing);
  window.show();
  auto* send=window.findChild<QPushButton*>("insert");
  auto* cancel=window.findChild<QPushButton*>("cancel");
  auto* state=window.findChild<QLabel*>("state");
  const auto ready=[&](const QString& step){
    if (barrier.isEmpty()) return true;
    if (!window.grab().save(barrier+"/"+step+".png")) return false;
    return QTest::qWaitFor([&]{return QFile::exists(barrier+"/"+step+".go");},90000);
  };
  if (missing) {
    return QTest::qWaitFor([&]{return state->text().contains("未预占");},16000) &&
           !send->isEnabled() && !cancel->isEnabled() &&
           snapshot(dir)=="UAT1\tqt-check\tTAP\tBLOCKED\n" && ready("blocked");
  }
  if (!QTest::qWaitFor([&]{return send->isEnabled();},16000) || cancel->isEnabled() ||
      !snapshot(dir).endsWith("\tWAITING\n") || !ready("ready")) return false;
  QTest::mouseClick(send,Qt::LeftButton);
  if (send->isEnabled() || !QTest::qWaitFor([&]{return cancel->isEnabled();},16000)) return false;
  const auto working=snapshot(dir);
  const QByteArray sys=vendor=="TAP"?"T042":"C042";
  if (working.count("\tWORKING\t0\n")!=3 || working.count(sys)!=3 || !ready("working")) return false;
  QTest::mouseClick(cancel,Qt::LeftButton);
  if (cancel->isEnabled() || !QTest::qWaitFor([&]{return state->text().startsWith("已撤");},16000)) return false;
  const auto done=snapshot(dir);
  if (done.count("\tCANCELED\t0\n")!=3 || done.count(sys)!=6 ||
      !done.mid(done.indexOf('\n')).startsWith(working.mid(working.indexOf('\n'))) ||
      send->isEnabled() || !ready("canceled")) return false;
  UatWindow duplicate(dir,"qt-check",vendor);
  return !duplicate.findChild<QPushButton*>("insert")->isEnabled() && snapshot(dir)==done;
}
int main(int argc,char** argv) {
  QApplication app(argc,argv);
  const auto args=app.arguments();
  if (args.size()==4) return check(args[1],args[2],args[3])?0:1;
  if (args.size()==5 && args[2]=="TAP" && args[4]=="--missing-state")
    return check(args[1],args[2],args[3],true)?0:1;
  if (args.size()!=1) return 2;
  QTemporaryDir tmp("/tmp/gt-uat-XXXXXX");
  if (!tmp.isValid() || !check(tmp.path()+"/denied","TAP",{},true)) return 1;
  return check(tmp.path()+"/ctp","CTP",{}) && check(tmp.path()+"/tap","TAP",{})?0:1;
}
