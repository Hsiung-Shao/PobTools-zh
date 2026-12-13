// Offline characterization checks for the passive-tree data updater (PassiveTreeUpdater).
//
// Safety net for refactoring it: every scenario runs the real updater on its real worker thread against a
// sandbox exeDir under %TEMP% and a fake network (HttpSetTestSource), so nothing touches the real Data\ or the
// internet. Report: <exeDir>pt_update_selftest.txt; exit 0 = all PASS.
#pragma once

#include <string>

// "pob-zh.exe --pt-update-selftest"
int RunPassiveUpdateSelfTest(const std::wstring& exeDir);
