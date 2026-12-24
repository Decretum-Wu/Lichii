# Automatic reports

A small anonymized report that Lichii sends by itself when a game crashes, the graphics driver fails or runs out of memory, or a game doesn't start. It is off until the player says yes. The Ctrl+F12 report is something else: see [bug-bundle.md](bug-bundle.md).

## What is reported

| What happened | How Lichii knows | Windows | Linux | macOS |
|---|---|---|---|---|
| Crash | The crash handler | Yes | Yes, with glibc | No |
| The graphics driver lost the device | `Device::ReportLoss` | Yes | Yes | Yes |
| Out of graphics memory | An uncaught `vk::Exception` about memory | Yes | Yes, with glibc | No |
| The game didn't start | `MainWindow::LoadROM` | Yes | Yes | Yes |

A missing key and a bad game file are not reported. Freezes are not detected yet.

Only published builds report (`BugReports::CanReportAutomatically`): the addresses of another build can't be read.

## How it goes

1. `Common::CrashRecord` keeps one line about the session in memory: the report without its failure.
2. A failing process writes that line and the failure to `bug-reports/crashes/crash-<process>.txt`. It allocates nothing and takes no lock of Lichii's. On Linux it is written from a signal handler, which is installed at every start and before the CPU backends install theirs, on Windows by `Common::Windows::InstallCrashHandler`.
3. The next start turns each record into a report (`BugReports::ReadCrashRecord`) and shows a card, one at a time, that gives the player 8 seconds to stop it. If Lichii closes before that, the record stays for the next start.
4. The record is deleted, and the report goes through the queue that also sends Ctrl+F12 reports to `POST /v1/auto-reports` ([UPLOAD-API.md](../../tools/bug-reports-server/UPLOAD-API.md)). When the first try fails, the card says that the report is saved for later. The queue goes on trying, also at the next start.

A failed launch leaves no record: its card appears when the player closes the error message. If Lichii closes within the 8 seconds, it isn't reported.

The same failure in the same build and game is sent once a day. Deleting its report allows it again. A no in Settings deletes the records and drops what is still waiting.

## Keeping it anonymous

`src/frontend_common/automatic_report.cpp` builds the report from a fixed list of fields, and the server refuses any other.

- Never add a field or a setting that holds text a player, a folder or another program could have written. Names of modules, threads and Linux systems come from fixed lists. Anything else becomes `other`.
- There is no ID of the player or the install. Each report has a new random key, and a date without a time.
- Memory is rounded to the sizes PCs are sold with.
- A new field also needs [bug-report-privacy.md](bug-report-privacy.md), the question in `src/lichii/automatic_reports_dialog.cpp` and `tools/bug-reports-server/automatic.go`.

The `[privacy]` tests put a fake name in every setting that holds text and in every fact about the PC, and fail if it is in a report.

## Trying it

Configure with `-DLICHII_BUG_REPORT_URL=http://127.0.0.1:8770 -DLICHII_BUILD_TAG=build-999` and run `tools/bug-reports-server`. `build/bin/crash_helper <folder> segv` crashes on purpose and leaves its record in the folder.
