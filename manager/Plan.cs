// SPDX-License-Identifier: GPL-3.0-only
namespace F2FSwin
{
    public enum Step
    {
        InstallDriver,
        SetTestSigning, // Then restart.
        OpenFirmware,   // Only the user can turn Secure Boot off.
        GiveUp
    }

    // What to do next on the way to a running driver. The same answer drives
    // the window and the task that continues after a restart.
    public static class Plan
    {
        public const int MaxBoots = 5;

        // The driver is x64 code, tested with kernel version 26100. Windows 11 24H2
        // was the first to have it.
        public static bool Supports(int build, ushort machine) { return build >= 26100 && machine == 0x8664; }

        // alreadySet: test signing was set before the last restart, so it
        // should be active by now. boots: restarts since the user began.
        public static Step Next(bool secureBoot, bool testSigning, bool alreadySet, int boots)
        {
            if (boots > MaxBoots) return Step.GiveUp;
            if (secureBoot) return Step.OpenFirmware;
            if (testSigning) return Step.InstallDriver;
            return alreadySet ? Step.GiveUp : Step.SetTestSigning;
        }

        // Restarts that BitLocker has to sit out, counted from this step, and one
        // to spare. Windows counts a start only seconds after it began and then
        // turns protection back on, while setup may already be at work.
        public static int Restarts(Step step)
        {
            return step == Step.OpenFirmware ? 3 : step == Step.SetTestSigning ? 2 : 0;
        }

        // left: restarts until protection comes back by itself. It is 0 when
        // protection is on, was suspended without a limit or does not exist.
        public static bool Suspend(bool on, int left, int restarts) { return on || (left > 0 && left < restarts); }
    }
}
