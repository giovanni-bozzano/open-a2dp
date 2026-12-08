#pragma once

// The status report as the settings window shows it: which section a report line belongs to,
// how its label reads, and the explanation behind the row. The report text itself is built by
// tools/common/StatusReport; this is only the window's presentation of it.

#include "StatusView.h"

#include <string>

namespace OpenA2dp::ConfigUi {

const wchar_t* SectionForLabel(const std::string& label);
std::wstring RowLabel(const std::string& label);
RowTone ToneForLabel(const std::string& label, const std::string& value);
const wchar_t* RowTipFor(const std::string& label);

} // namespace OpenA2dp::ConfigUi
