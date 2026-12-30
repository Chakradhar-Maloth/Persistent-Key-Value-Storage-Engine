#include "kv/status.h"

namespace kv {

std::string Status::ToString() const {
  const char* name = "Unknown";
  switch (code_) {
    case Code::kOk: return "Ok";
    case Code::kNotFound: name = "NotFound"; break;
    case Code::kInvalidArgument: name = "InvalidArgument"; break;
    case Code::kCorruption: name = "Corruption"; break;
    case Code::kIOError: name = "IOError"; break;
    case Code::kBusy: name = "Busy"; break;
    case Code::kReadOnly: name = "ReadOnly"; break;
  }
  return message_.empty() ? name : std::string(name) + ": " + message_;
}

}  // namespace kv
