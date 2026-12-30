#ifdef NDEBUG
#undef NDEBUG
#endif
#include "terminal_window.hpp"
#include <QApplication>
#include <QComboBox>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <cassert>

template<class T>
T* get(QWidget& w,const char* name) {
  auto* widget=w.findChild<T*>(name);
  assert(widget);
  return widget;
}
void click(QWidget& w,const char* name) {
  auto* b=get<QAbstractButton>(w,name);
  assert(b->isEnabled());
  b->click();
}
void idle(TerminalWindow& w) {
  assert(QTest::qWaitFor([&]{return w.idle();},10000));
}

int main(int argc,char** argv) {
  QApplication app(argc,argv);
  QTemporaryDir home;
  assert(home.isValid());
  {
    TerminalWindow w("17","Alice",home.path());
    w.show();
    idle(w);
    auto* submit=get<QPushButton>(w,"submit");
    auto* apply=get<QPushButton>(w,"apply");
    auto* follow=get<QRadioButton>(w,"follow");
    auto* product=get<QComboBox>(w,"product");
    auto* result=get<QLabel>(w,"effect");
    auto* status=get<QLabel>(w,"receipt");
    assert(follow->isChecked() && !apply->isEnabled() && submit->isEnabled());
    click(w,"net");
    assert(!submit->isEnabled() && apply->isEnabled());
    click(w,"cancel");
    idle(w);
    assert(follow->isChecked() && !apply->isEnabled());
    click(w,"net");
    click(w,"apply");
    idle(w);
    product->setCurrentIndex(1);
    idle(w);
    assert(result->text().contains("C") && result->text().contains("平仓"));
    assert(status->text().isEmpty());
    QTimer::singleShot(0,[]{
      auto* box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
      assert(box);
      box->button(QMessageBox::Cancel)->click();
    });
    click(w,"submit");
    idle(w);
    assert(status->text().isEmpty());
    QTimer::singleShot(0,[]{
      auto* box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
      assert(box);
      box->button(QMessageBox::Ok)->click();
    });
    click(w,"submit");
    idle(w);
    assert(status->text().contains("C") && !submit->isEnabled());
    click(w,"explicit");
    click(w,"apply");
    idle(w);
    product->setCurrentIndex(0);
    idle(w);
    auto* intent=get<QComboBox>(w,"intent");
    assert(intent->isEnabled() && !submit->isEnabled());
    intent->setCurrentIndex(1);
    idle(w);
    assert(result->text().contains("N") && submit->isEnabled());
    if (argc==2) assert(w.grab().save(QString::fromLocal8Bit(argv[1])));
  }
  {
    TerminalWindow w("17","Alice",home.path());
    idle(w);
    assert(get<QRadioButton>(w,"explicit")->isChecked());
    click(w,"restore");
    click(w,"cancel");
    idle(w);
    assert(get<QRadioButton>(w,"explicit")->isChecked());
    click(w,"restore");
    click(w,"apply");
    idle(w);
    assert(get<QRadioButton>(w,"follow")->isChecked());
  }
  TerminalWindow next("17","Alice",home.path());
  idle(next);
  assert(get<QRadioButton>(next,"follow")->isChecked());
}
