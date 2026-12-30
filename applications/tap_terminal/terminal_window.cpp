#include "terminal_window.hpp"
#include <QButtonGroup>
#include <QComboBox>
#include <QCoreApplication>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonArray>
#include <QSignalBlocker>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QVBoxLayout>

namespace {
QLabel* label(const QString& text, const char* name) {
  auto* item=new QLabel;
  item->setObjectName(name);
  item->setTextFormat(Qt::PlainText);
  item->setText(text);
  item->setWordWrap(true);
  return item;
}
QPushButton* button(const QString& text,const char* name) {
  auto* item=new QPushButton(text);
  item->setObjectName(name);
  item->setAutoDefault(false);
  return item;
}
QComboBox* combo(const char* name,const QStringList& values) {
  auto* item=new QComboBox;
  item->setObjectName(name);
  item->addItems(values);
  return item;
}
QString effectName(const QString& code) {
  if (code=="O") return "O   开仓";
  if (code=="C") return "C   平仓";
  if (code=="T") return "T   平今";
  if (code=="N") return "N   不分开平";
  return {};
}
}

TerminalWindow::TerminalWindow(const QString& tenant,const QString& trader,const QString& directory)
    : tenant_(tenant), trader_(trader) {
  setWindowTitle("GTraderPlatform · 离线交易终端");
  resize(852,584);
  setMinimumWidth(780);
  setStyleSheet(R"(
    TerminalWindow,QWidget { background:#f2f5f8; color:#183247; font-size:14px; }
    QFrame#card {background:white; border:1px solid #d9e3e9; border-radius:12px;}
    QLabel,QRadioButton {background:transparent;}
    QLabel#title {font-size:22px; font-weight:bold;}
    QLabel#heading {font-size:17px; font-weight:bold;}
    QLabel#caption,QLabel#identity {color:#586e7f; font-size:13px;}
    QLabel#state {color:#0b685f; font-weight:bold;}
    QLabel#effect {background:#eaf5f2; color:#135e58; padding:12px; border-radius:6px; font-weight:bold;}
    QLabel#notice {color:#965315; min-height:37px;}
    QLabel#receipt {color:#155b78; min-height:36px;}
    QRadioButton {font-weight:bold; min-height:23px; spacing:8px;}
    QRadioButton:disabled {color:#7d919c;}
    QRadioButton::indicator {width:14px; height:14px; border-radius:8px; border:1px solid #9ab0bb; background:white;}
    QRadioButton::indicator:checked {background:#137a6e; border-color:#137a6e;}
    QRadioButton:checked {color:#096d62;}
    QComboBox::drop-down {border:none; width:26px;}
    QComboBox,QPushButton {min-height:30px; padding:2px 10px; border:1px solid #cad7df;
      border-radius:6px; background:white;}
    QPushButton:hover,QComboBox:focus {border-color:#128070;}
    QPushButton#apply,QPushButton#submit {background:#096d62; color:white; font-weight:bold; border:none;}
    QPushButton#apply:hover,QPushButton#submit:hover {background:#095b52;}
    QPushButton:disabled,QPushButton#apply:disabled,QPushButton#submit:disabled,QComboBox:disabled {
      background:#eaf0f4; color:#758995; border:none;}
  )");
  auto* root=new QVBoxLayout(this);
  root->setContentsMargins(22,20,22,16);
  root->setSpacing(14);
  auto* header=new QHBoxLayout;
  header->addWidget(label("交易终端   /   易盛外盘","title"),1);
  identity_=label("正在连接平台…","identity");
  identity_->setAlignment(Qt::AlignRight|Qt::AlignVCenter);
  header->addWidget(identity_,1);
  root->addLayout(header);
  auto* columns=new QHBoxLayout;
  columns->setSpacing(16);
  root->addLayout(columns,1);
  const auto card=[&](const QString& title) {
    auto* frame=new QFrame;
    frame->setObjectName("card");
    auto* box=new QVBoxLayout(frame);
    box->setContentsMargins(20,20,20,18);
    box->setSpacing(10);
    box->addWidget(label(title,"heading"));
    columns->addWidget(frame,1);
    return box;
  };
  auto* settings=card("交易设置   ·   开平模式");
  state_=label("正在读取交易员偏好…","state");
  settings->addWidget(state_);
  modes_=new QButtonGroup(this);
  const auto option=[&](const char* name,const QString& title,const QString& description) {
    auto* b=new QRadioButton(title);
    b->setObjectName(name);
    modes_->addButton(b,int(modes_->buttons().size()));
    settings->addSpacing(4);
    settings->addWidget(b);
    auto* help=label(description,"caption");
    help->setContentsMargins(25,0,0,0);
    settings->addWidget(help);
  };
  option("follow","跟随品种","使用平台核准的默认开平方式。");
  option("net","N   只选买卖方向","平台根据品种和持仓转换开平标志。");
  option("explicit","C/T   指定开平","每笔委托明确选择开仓、平仓或平今。");
  settings->addStretch();
  notice_=label({},"notice");
  settings->addWidget(notice_);
  auto* buttons=new QHBoxLayout;
  restore_=button("恢复默认","restore");
  cancel_=button("取消","cancel");
  apply_=button("应用","apply");
  buttons->addWidget(restore_);
  buttons->addStretch();
  buttons->addWidget(cancel_);
  buttons->addWidget(apply_);
  settings->addLayout(buttons);
  reload_=button("重新读取偏好","reload");
  settings->addWidget(reload_);

  auto* order=card("模拟委托");
  order->addWidget(label("合成合约  /  原生开平模式","caption"));
  product_=combo("product",{});
  order->addWidget(product_);
  inventory_=label({},"caption");
  order->addWidget(inventory_);
  auto* selectors=new QHBoxLayout;
  side_=combo("side",{"买入","卖出"});
  intent_=combo("intent",{"开仓","平仓","平今"});
  selectors->addWidget(side_,1);
  selectors->addWidget(intent_,1);
  order->addLayout(selectors);
  terms_=label("等待平台预览","caption");
  order->addWidget(terms_);
  order->addSpacing(4);
  order->addWidget(label("平台转换结果","caption"));
  effect_=label("尚无预览","effect");
  order->addWidget(effect_);
  receipt_=label({},"receipt");
  order->addWidget(receipt_);
  order->addStretch();
  refresh_=button("刷新预览","refresh");
  submit_=button("确认模拟委托","submit");
  order->addWidget(refresh_);
  order->addWidget(submit_);
  root->addWidget(label("离线模拟   ·   使用合成持仓和昨仓优先场景，已提交委托保持在途。不会向外部柜台发单。","caption"));

  connect(modes_,&QButtonGroup::idClicked,this,[this]{ edit(); });
  connect(restore_,&QPushButton::clicked,this,[this]{ modes_->button(0)->setChecked(true); edit(); });
  connect(cancel_,&QPushButton::clicked,this,[this]{ modes_->button(applied_)->setChecked(true); edit(); });
  connect(apply_,&QPushButton::clicked,this,[this]{request({{"op","save"},{"mode",modes_->checkedId()}});});
  connect(reload_,&QPushButton::clicked,this,[this]{request({{"op","reload"}});});
  for (auto* picker:{product_,side_,intent_})
    connect(picker,&QComboBox::currentIndexChanged,this,[this]{preview();});
  connect(refresh_,&QPushButton::clicked,this,&TerminalWindow::preview);
  connect(submit_,&QPushButton::clicked,this,&TerminalWindow::confirm);
  expiry_.setSingleShot(true);
  connect(&expiry_,&QTimer::timeout,this,[this]{
    token_=0;
    effect_->setText("预览已过期，请刷新后再提交。");
    controls();
  });
  timeout_.setSingleShot(true);
  connect(&timeout_,&QTimer::timeout,this,&TerminalWindow::disconnected);
  connect(&service_,&QProcess::readyReadStandardOutput,this,[this]{
    while (service_.canReadLine()) receive(QJsonDocument::fromJson(service_.readLine()).object());
  });
  connect(&service_,&QProcess::errorOccurred,this,[this]{disconnected();});
  connect(&service_,&QProcess::finished,this,[this]{disconnected();});
  controls();
  timeout_.start(15000);
  service_.start(QCoreApplication::applicationDirPath()+"/gtrader_terminal_service",
                 {tenant,trader,directory});
}

TerminalWindow::~TerminalWindow() {
  service_.disconnect(this);
  service_.closeWriteChannel();
  if (service_.state()!=QProcess::NotRunning && !service_.waitForFinished(3000)) {
    service_.kill();
    service_.waitForFinished();
  }
}

void TerminalWindow::controls() {
  const bool active=connected_ && idle() && loaded_;
  const bool dirty=modes_->checkedId()!=applied_;
  for (auto* mode:modes_->buttons()) mode->setEnabled(active);
  restore_->setEnabled(active && modes_->checkedId()!=0);
  apply_->setEnabled(active && dirty);
  cancel_->setEnabled(active && dirty);
  reload_->setEnabled(connected_ && idle() && (!dirty || !loaded_));
  product_->setEnabled(active && !dirty);
  side_->setEnabled(active && !dirty);
  intent_->setEnabled(active && !dirty && applied_==2);
  intent_->setVisible(applied_==2);
  refresh_->setEnabled(active && !dirty);
  submit_->setEnabled(active && !dirty && token_>0);
}

void TerminalWindow::edit() {
  if (applied_==modes_->checkedId()) {
    notice_->clear();
    preview();
    return;
  }
  token_=0;
  expiry_.stop();
  notice_->setText("尚未应用。仅后续新单使用新的开平方式。");
  effect_->setText("请先应用或取消设置。");
  controls();
}

void TerminalWindow::preview() {
  if (!idle() || !loaded_ || modes_->checkedId()!=applied_) return;
  const auto intent=applied_==0 ? "auto" : applied_==1 ? "N" :
      intent_->currentIndex()==0 ? "O" : intent_->currentIndex()==1 ? "C" : "T";
  inventory_->setText(product_->currentData(Qt::UserRole+1).toString());
  terms_->setText("正在预览…");
  effect_->setText("等待平台校验");
  request({{"op","preview"},{"product",product_->currentData().toString()},
           {"side",side_->currentIndex()==0 ? "buy":"sell"},{"intent",intent}});
}

void TerminalWindow::confirm() {
  const auto ticket=token_;
  if (!ticket || !submit_->isEnabled()) return;
  const auto text=identity_->text()+"\n"+product_->currentText()+"\n"+terms_->text()+
      "\n"+state_->text()+"\n柜台标志   "+effect_->text()+"\n仅在本次离线会话中生成模拟委托。";
  QMessageBox dialog(QMessageBox::Question,"确认模拟委托",text,
                     QMessageBox::Ok|QMessageBox::Cancel,this);
  dialog.setTextFormat(Qt::PlainText);
  dialog.setDefaultButton(QMessageBox::Cancel);
  dialog.button(QMessageBox::Ok)->setText("提交模拟委托");
  dialog.button(QMessageBox::Cancel)->setText("取消");
  if (dialog.exec()==QMessageBox::Ok && submit_->isEnabled() && ticket==token_)
    request({{"op","submit"},{"token",ticket}});
}

void TerminalWindow::request(QJsonObject message) {
  if (!idle() || !connected_) return;
  waiting_=message.value("op").toString();
  token_=0;
  expiry_.stop();
  controls();
  const auto frame=QJsonDocument(message).toJson(QJsonDocument::Compact)+'\n';
  timeout_.start(15000);
  if (service_.write(frame)!=frame.size()) disconnected();
}

void TerminalWindow::receive(const QJsonObject& reply) {
  const auto op=reply.value("op").toString();
  if (op.isEmpty() || op!=waiting_ || !reply.value("ok").isBool()) return disconnected();
  timeout_.stop();
  waiting_.clear();
  const bool ok=reply.value("ok").toBool();
  const auto error=reply.value("error").toString("平台未确认请求");
  if (op=="hello" || op=="reload" || op=="save") {
    if (op=="hello") {
      if (reply.value("trader").toString()!=trader_ || reply.value("tenant").toString()!=tenant_)
        return disconnected();
      const QSignalBlocker block(product_);
      for (const auto& item:reply.value("instruments").toArray()) {
        const auto instrument=item.toObject();
        const auto key=instrument.value("product").toString();
        const auto prior=instrument.value("initialShortPrior").toInt(-1);
        const auto today=instrument.value("initialShortToday").toInt(-1);
        if (key.size()!=1 || !QString("NCT").contains(key) || prior<0 || today<0 ||
            product_->findData(key)>=0) return disconnected();
        const auto title=instrument.value("symbol").toString()+" "+instrument.value("contract").toString();
        product_->addItem(title+"    ·    "+key+(key=="N" ? " 不分开平" : key=="C" ? " 区分开平" : " 区分平今"),key);
        product_->setItemData(product_->count()-1,QString("期初空仓     昨仓 %1 手     今仓 %2 手").arg(prior).arg(today),
                              Qt::UserRole+1);
      }
      if (!product_->count()) return disconnected();
      connected_=true;
      identity_->setText("模拟租户 "+tenant_+"   /   交易员 "+trader_);
    }
    loaded_=ok;
    if (!ok) {
      state_->setText("偏好未确认，已停用下单");
      effect_->setText("需重新读取偏好");
      notice_->setText(error);
      terms_->clear();
      return controls();
    }
    const int mode=reply.value("mode").toInt(-1);
    if (mode<0 || mode>2 || (op=="save" && mode!=modes_->checkedId())) return disconnected();
    applied_=mode;
    modes_->button(mode)->setChecked(true);
    state_->setText("当前使用   "+modes_->button(mode)->text());
    notice_->setText(op=="save" ? "已保存。切换模式不会改变已有委托。" : "");
    return preview();
  }
  if (op=="preview") {
    if (ok) {
      token_=reply.value("token").toInt();
      native_=reply.value("native").toString();
      const auto lots=reply.value("lots").toInt();
      const auto price=reply.value("price").toString();
      if (token_<=0 || effectName(native_).isEmpty() || lots<=0 || price.isEmpty()) return disconnected();
      terms_->setText(QString("%1  %2 手     ·     限价 %3").arg(side_->currentText()).arg(lots).arg(price));
      effect_->setText(effectName(native_));
      expiry_.start(29500);
    } else {
      terms_->setText("不生成委托");
      effect_->setText("已拦截   ·   "+error);
    }
  } else if (op=="submit") {
    if (!ok || reply.value("native").toString()!=native_) {
      receipt_->setText(ok ? "标志不符，请核对原单。" : error);
      effect_->setText("本次预览已失效，未自动重发。");
    } else {
      receipt_->setText("上笔在途   ·   "+product_->currentText().section("    ·",0,0)+"   ·   "+
                        effectName(native_)+"\n"+terms_->text());
      return preview();
    }
  }
  controls();
}

void TerminalWindow::disconnected() {
  if (!connected_ && idle()) return;
  if (waiting_=="submit") receipt_->setText("委托结果未确认，禁止自动重发。");
  connected_=loaded_=false;
  waiting_.clear();
  token_=0;
  timeout_.stop();
  expiry_.stop();
  state_->setText("与平台的连接不可用");
  notice_->setText("请检查平台服务与模拟身份，重新启动终端。");
  effect_->setText("已停止接单");
  terms_->clear();
  controls();
}
