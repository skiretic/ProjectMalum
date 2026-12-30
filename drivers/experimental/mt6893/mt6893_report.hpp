// SPDX-License-Identifier: MIT
#pragma once
/* Why the last run of macOS ended badly, into a file on macOS's own disk (mt6893_report.cpp). */

#include <stdint.h>

namespace malum::mt6893_report {

/* If the loader has kept a report, a thread writes it to /Library/Logs/Malum-crash-reports.txt once that can be written.
 * malum_report=0: never; the report then stays in memory for Linux. */
void start() noexcept;

} // namespace malum::mt6893_report
