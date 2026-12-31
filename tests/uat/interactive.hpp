#pragma once
#include "uat_session.hpp"
#include <functional>

namespace uat {
// The console is a private pipe from one Qt process. Only the SPI worker
// handles the platform frontend. The command loop waits on the other thread.
using ShowWorking=std::function<void(const CThostFtdcOrderField&)>;
bool interactive(Front&,bool,CThostFtdcOrderField (&)[2],const ShowWorking&,bool missing);
}
