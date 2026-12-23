//////////////////////////////////////////////////////////////////////
//
//  KernelProbe.swift - Shows, without a window, that the GPU kernels
//    built into the app work.  The same check as `rise --kernel-check`.
//    Prints the report and exits with 0 (passed) or 1 (failed).
//
//      RISE_GUI_HEADLESS_PROBE=kernels \
//        <path-to>/RISE-GUI.app/Contents/MacOS/RISE-GUI
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

import Foundation

enum KernelProbe {
    static func runIfRequested() {
        guard ProcessInfo.processInfo.environment["RISE_GUI_HEADLESS_PROBE"] == "kernels" else { return }
        var report: NSString?
        let passed = RISEViewportBridge.runKernelBuildCheck(&report)
        print((report as String?) ?? "", terminator: "")
        print("KernelProbe: \(passed ? "PASS" : "FAIL")")
        fflush(stdout)
        exit(passed ? 0 : 1)
    }
}
