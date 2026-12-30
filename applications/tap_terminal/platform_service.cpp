#include "offline_desk.hpp"
#include "trader_preferences.hpp"
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QRandomGenerator>
#include <QtCore/QTemporaryDir>
#include <charconv>
#include <chrono>
#include <future>
#include <iostream>
#include <limits>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace {
using namespace gtrader::execution_projection::counter;
using Trader=TapTraderModeV1;
using Mode=Trader::Mode;
using Reason=Trader::Reason;
using Timer=std::chrono::steady_clock;

QJsonObject failure(const QString& op,const QString& message) {
  return {{"op",op},{"ok",false},{"error",message}};
}

QString explanation(Reason reason) {
  switch (reason) {
    case Reason::InvalidIntent: return "开平意图与已应用的交易员模式不符";
    case Reason::Unsupported: return "品种不支持该开平标志";
    case Reason::Busy: return "该合约尚有未终结委托，无法保证开平意图";
    case Reason::Hedged: return "存在双向持仓，无法安全转换";
    case Reason::OppositePosition: return "指定开仓会先平掉反向持仓";
    case Reason::Insufficient: return "可用仓位或预留容量不足";
    case Reason::AmbiguousDay: return "今昨仓分配无法保证，不自动拆单";
    default: return "模拟柜台尚未就绪";
  }
}

QString effect(char code) { return QString(QChar::fromLatin1(code)); }

// The protocol only accepts flat objects. QJsonDocument alone collapses
// repeated keys. Count unquoted separators to reject duplicates as well.
QJsonObject parse(const QByteArray& line) {
  const auto doc=QJsonDocument::fromJson(line);
  if (!doc.isObject()) return {};
  bool quoted=false,escape=false;
  qsizetype separators=0;
  for (char byte:line) {
    if (escape) escape=false;
    else if (quoted && byte=='\\') escape=true;
    else if (byte=='"') quoted=!quoted;
    else if (!quoted && byte==':') ++separators;
  }
  return separators==doc.object().size() ? doc.object() : QJsonObject{};
}

struct Pending {
  char product{},native{};
  Side side{};
  Offset intent{};
  int token{};
  Timer::time_point expires;
};

class Platform final {
  const std::filesystem::path root_;
  TapTraderPreferencesV1 preferences_;
  // Destroy the desk and join its asynchronous writer before deleting the session.
  std::unique_ptr<QTemporaryDir> session_;
  std::unique_ptr<TapOfflineDeskV1> desk_;
  bool loaded_{};
  std::optional<Pending> pending_;
  int sequence_{QRandomGenerator::global()->bounded(1'000'000'000)};

  QJsonObject settings(const QString& op,std::optional<Mode> save={}) {
    // No storage access is permitted during preview or submission.
    loaded_=false;
    const auto error=std::async(std::launch::async,[this,save]() -> QString {
      struct stat st{};
      if (::lstat(root_.c_str(),&st)!=0 || !S_ISDIR(st.st_mode) || st.st_uid!=::geteuid() ||
          (st.st_mode&0777)!=0700) return "平台数据目录必须为当前用户所有，权限为 0700";
      const bool ok=save ? preferences_.save(*save) : preferences_.load();
      return ok ? QString{} : QString::fromStdString(preferences_.error());
    }).get();
    if (!error.isEmpty()) return failure(op,error);
    if (!desk_) {
      session_=std::make_unique<QTemporaryDir>(QString::fromStdString((root_/"session-XXXXXX").string()));
      if (!session_->isValid()) return failure(op,"无法创建独立模拟会话目录");
      auto desk=std::make_unique<TapOfflineDeskV1>(preferences_.choice(),
          session_->filePath("orders").toStdString());
      if (!desk->ready()) return failure(op,"模拟柜台初始化失败");
      desk_=std::move(desk);
    }
    loaded_=true;
    return {{"op",op},{"ok",true},{"mode",int(preferences_.choice()->mode())}};
  }

  QJsonObject preview(const QJsonObject& request) {
    const auto product=request.value("product").toString();
    const auto side=request.value("side").toString();
    const auto intent=request.value("intent").toString();
    if (request.size()!=4 || (product!="N" && product!="C" && product!="T") ||
        (side!="buy" && side!="sell")) return failure("preview","品种或方向无效");
    Pending next{};
    next.product=product.front().toLatin1();
    next.side=side=="buy" ? Side::Buy : Side::Sell;
    if (intent=="auto") next.intent=Offset::Unknown;
    else if (intent=="N") next.intent=Offset::Net;
    else if (intent=="O") next.intent=Offset::Open;
    else if (intent=="C") next.intent=Offset::Close;
    else if (intent=="T") next.intent=Offset::CloseToday;
    else return failure("preview","开平意图无效");
    const auto decision=desk_->preview(next.product,next.side,next.intent);
    if (decision.reason!=Reason::Allowed) return failure("preview",explanation(decision.reason));
    switch (decision.native) {
      case Offset::Net: next.native='N'; break;
      case Offset::Open: next.native='O'; break;
      case Offset::Close: next.native='C'; break;
      case Offset::CloseToday: next.native='T'; break;
      default: return failure("preview","柜台标志不可用");
    }
    if (sequence_==std::numeric_limits<int>::max()) return failure("preview","预览编号已用尽");
    next.expires=Timer::now()+std::chrono::seconds(30);
    next.token=++sequence_;
    pending_=next;
    return {{"op","preview"},{"ok",true},{"native",effect(next.native)},{"token",next.token},
            {"price",next.side==Side::Buy ? "25.00" : "24.50"},{"lots",1}};
  }

public:
  Platform(std::filesystem::path root,U tenant,Id trader)
      :root_(std::move(root)),preferences_(root_/"modes",tenant,trader) {}

  QJsonObject hello(U tenant,const QString& trader) {
    auto result=settings("hello");
    result["tenant"]=QString::number(tenant);
    result["trader"]=trader;
    QJsonArray contracts;
    for (const auto& info:TapOfflineDeskV1::instruments()) {
      contracts.append(QJsonObject{{"symbol",QString::fromUtf8(info.symbol.data(),qsizetype(info.symbol.size()))},
                                   {"contract","2412"},{"product",effect(info.mode)},
                                   {"initialShortPrior",int(info.opening.short_yesterday)},
                                   {"initialShortToday",int(info.opening.short_today)}});
    }
    result["instruments"]=contracts;
    return result;
  }

  QJsonObject dispatch(const QJsonObject& request) {
    // Every frame consumes the previous preview, even a malformed frame.
    const auto pending=std::exchange(pending_,std::nullopt);
    const auto op=request.value("op").toString();
    if (op=="reload" && request.size()==1) return settings(op);
    if (!loaded_) return failure(op,"请先重新加载交易员偏好");
    if (op=="save") {
      const int mode=request.value("mode").toInt(-1);
      if (request.size()!=2 || mode<0 || mode>2) return failure(op,"交易员模式无效");
      return settings(op,Mode(mode));
    }
    if (op=="preview") return preview(request);
    if (op=="submit") {
      if (request.size()!=2 || !pending || request.value("token").toInt(-1)!=pending->token ||
          Timer::now()>=pending->expires) return failure(op,"预览已失效，请重新预览");
      const char native=desk_->submit(pending->product,pending->side,pending->intent);
      if (!native) return failure(op,"平台未确认提交，请核对在途委托，禁止自动重发");
      if (native!=pending->native) {
        loaded_=false;
        return failure(op,"原生标志与预览不一致，保留未决，禁止重发");
      }
      return {{"op",op},{"ok",true},{"native",effect(native)}};
    }
    return failure(op,"请求格式或操作无效");
  }
};

void reply(const QJsonObject& response) {
  std::cout << QJsonDocument(response).toJson(QJsonDocument::Compact).constData() << std::endl;
}
}

// The local simulator is launched with a fixed identity by its parent.
// No account credentials, destination or vendor API can be supplied here.
int main(int argc,char** argv) try {
  if (argc!=4) {
    reply(failure("hello","缺少租户、交易员或数据目录"));
    return 1;
  }
  const std::string_view number(argv[1]);
  std::uint64_t tenant{};
  const auto parsed=std::from_chars(number.data(),number.data()+number.size(),tenant);
  const auto trader=QString::fromUtf8(argv[2]);
  const gtrader::execution_projection::counter::Id id(argv[2]);
  if (parsed.ec!=std::errc{} || parsed.ptr!=number.data()+number.size() || !tenant ||
      !id || trader.trimmed().isEmpty() || trader.toUtf8()!=argv[2] || !*argv[3]) {
    reply(failure("hello","租户、交易员或数据目录无效"));
    return 1;
  }
  Platform platform(argv[3],tenant,id);
  reply(platform.hello(tenant,trader));
  char line[1025]{};
  while (std::cout) {
    if (std::cin.getline(line,sizeof(line))) {
      if (std::cin.eof()) break; // An incomplete request cannot be a command.
      reply(platform.dispatch(parse(QByteArray::fromRawData(line,int(std::cin.gcount()-1)))));
    } else {
      if (std::cin.eof() || std::cin.bad()) break;
      std::cin.clear();
      std::cin.ignore(std::numeric_limits<std::streamsize>::max(),'\n');
      reply(platform.dispatch({}));
    }
  }
  return 0;
} catch (...) {
  // Do not repeat a command if the platform loses its state.
  return 1;
}
