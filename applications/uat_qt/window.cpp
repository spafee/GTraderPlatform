#include "window.hpp"
#include <QCoreApplication>
#include <QDir>
#include <QLabel>
#include <QLocalSocket>
#include <QPushButton>
#include <QRegularExpression>
#include <QVBoxLayout>

UatWindow::UatWindow(const QString& directory,const QString& batch,const QString& counter,bool missing)
    :run(batch.toUtf8()),vendor(counter.toUtf8()),symbol(vendor=="TAP"?"ES2412":"rb2501") {
  setWindowTitle("GTrader · UAT 1.0 离线报撤");
  setStyleSheet("QWidget{background:#f4f7fa;color:#17334a;font-size:14px}"
                "QLabel#title{font-size:22px;font-weight:600}"
                "QLabel#state{background:#e2eef7;padding:12px;border-radius:5px}"
                "QPushButton{border:0;background:#00695f;color:white;border-radius:5px;padding:12px}"
                "QPushButton#cancel{background:#9c4614}"
                "QPushButton:disabled,QPushButton#cancel:disabled{background:#dce3ea;color:#617283}");
  auto* layout=new QVBoxLayout(this);
  layout->setContentsMargins(24,22,24,22);
  layout->setSpacing(14);
  auto* title=new QLabel(counter+"   /   "+QString::fromLatin1(symbol));
  title->setObjectName("title");
  layout->addWidget(title);
  layout->addWidget(new QLabel("离线模拟   ·   合成行情与合约状态   ·   批次 "+batch));
  layout->addWidget(new QLabel("买开 1 手     限价 100 跳     报单引用 000042"));
  system=new QLabel("柜台系统号    待回报");
  layout->addWidget(system);
  status=new QLabel;
  status->setObjectName("state");
  layout->addWidget(status);
  auto* actions=new QHBoxLayout;
  insert=new QPushButton("模拟报单");
  insert->setObjectName("insert");
  cancel=new QPushButton("撤销原单");
  cancel->setObjectName("cancel");
  actions->addWidget(insert);
  actions->addWidget(cancel);
  layout->addLayout(actions);
  layout->addWidget(new QLabel("关闭窗口会停止只读核对，不会自动撤单。"));
  timer.setSingleShot(true);
  connect(&timer,&QTimer::timeout,this,&UatWindow::fail);
  updatePhase(Phase::Starting,"等待平台登录");
  if ((missing && vendor!="TAP") || !QDir::isAbsolutePath(directory) || !QRegularExpression("\\A[A-Za-z0-9_-]{1,32}\\z").match(batch).hasMatch()
      || (vendor!="TAP" && vendor!="CTP") || !QDir().mkdir(directory)
      || !QFile::setPermissions(directory,QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner)) {
    fail();
    return;
  }
  mirror.setSocketOptions(QLocalServer::UserAccessOption);
  connect(&mirror,&QLocalServer::newConnection,this,&UatWindow::serve);
  if (!mirror.listen(directory+"/orders.sock")) { fail(); return; }
  connect(&service,&QProcess::readyReadStandardOutput,this,&UatWindow::receive);
  connect(&service,&QProcess::errorOccurred,this,[this]{ fail(); });
  connect(&service,&QProcess::finished,this,[this](int code,QProcess::ExitStatus exit){
    receive();
    if (code || exit!=QProcess::NormalExit || (phase!=Phase::Finished && phase!=Phase::Blocked)) fail();
  });
  connect(insert,&QPushButton::clicked,this,[this]{
    if (phase!=Phase::Ready) return;
    updatePhase(Phase::Inserting,"已提交 · 等待柜台回报");
    if (service.write("BUY "+symbol+" 000042 1 100\n")<0) fail();
  });
  connect(cancel,&QPushButton::clicked,this,[this]{
    if (phase!=Phase::Working) return;
    updatePhase(Phase::Canceling,"已申请撤单 · 等待原单终态");
    if (service.write("CANCEL 000042 "+systemId+"\n")<0) fail();
  });
  service.start(QCoreApplication::applicationDirPath()+"/uat_orders",
                {directory+"/evidence",batch,missing?"--missing-state":"--qt",counter});
}

UatWindow::~UatWindow() {
  mirror.close();
  service.disconnect(this);
  service.closeWriteChannel();
  if (service.state()!=QProcess::NotRunning) service.waitForFinished(1500);
}
void UatWindow::updatePhase(Phase next,const QString& text) {
  phase=next;
  timer.stop();
  if (next==Phase::Starting || next==Phase::Inserting || next==Phase::Canceling) timer.start(15000);
  status->setText(text);
  insert->setEnabled(next==Phase::Ready);
  cancel->setEnabled(next==Phase::Working);
}
void UatWindow::fail() {
  updatePhase(Phase::Failed,"状态未确认 · 已停止操作，请核对原始记录");
  mirror.close();
}
void UatWindow::receive() {
  while (phase!=Phase::Failed && service.canReadLine()) {
    QByteArray line=service.readLine();
    line.chop(1);
    if (line.startsWith("counter_records=")) continue; // cold audit diagnostics
    if (phase==Phase::Starting && line=="BLOCKED") {
      updatePhase(Phase::Blocked,"缺少合约交易状态 · 禁止报单 · 未预占");
      return;
    }
    if (phase==Phase::Starting && line=="READY "+symbol) {
      updatePhase(Phase::Ready,"平台已就绪 · 等待模拟报单");
      continue;
    }
    if (phase!=Phase::Inserting && phase!=Phase::Canceling) { fail(); return; }
    const bool first=phase==Phase::Inserting;
    const QByteArray state=first?"WORKING":"CANCELED";
    if (line!=state) {
      const auto fields=line.split('\t');
      const auto index=pending.count('\n');
      static const QList<QByteArray> sources{"client","platform","counter"};
      if (fields.size()!=12 || index>=3 || fields[0]!=sources[index] || fields[1]!=run ||
          fields[2]!=vendor || fields[3]!="20241128" || fields[4]!=symbol || fields[5]!="000042" ||
          fields[6].isEmpty() || (!systemId.isEmpty() && fields[6]!=systemId) ||
          fields[7]!="BUY" || fields[8]!="100" || fields[9]!="1" || fields[10]!=state || fields[11]!="0") {
        fail(); return;
      }
      systemId=fields[6];
      pending+=line+'\n';
      continue;
    }
    if (pending.count('\n')!=3) { fail(); return; }
    rows+=pending;
    pending.clear();
    system->setText("柜台系统号    "+QString::fromLatin1(systemId));
    if (first) updatePhase(Phase::Working,"已报 · 排队中 · 成交 0 手");
    else updatePhase(Phase::Finished,"已撤 · 原单查询及回演一致 · 成交 0 手");
  }
}
void UatWindow::serve() {
  // A local reader gets one immutable snapshot, never a command channel.
  while (auto* socket=mirror.nextPendingConnection()) {
    connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);
    QByteArray state;
    switch (phase) {
      case Phase::Starting: state="STARTING"; break;
      case Phase::Ready: state="WAITING"; break;
      case Phase::Blocked: state="BLOCKED"; break;
      case Phase::Inserting: state="INSERTING"; break;
      case Phase::Working: state="WORKING"; break;
      case Phase::Canceling: state="CANCELING"; break;
      case Phase::Finished: state="CANCELED"; break;
      case Phase::Failed: socket->disconnectFromServer(); continue;
    }
    socket->write("UAT1\t"+run+"\t"+vendor+"\t"+state+"\n"+rows);
    socket->disconnectFromServer();
  }
}
