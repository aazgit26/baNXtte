// Nintendo Switch (homebrew, libnx) parts of the frontend. Kept apart from main.cpp so that
// libnx's <switch.h>, with its short type names and macros, is only seen by one file.
#pragma once
#ifdef __SWITCH__
#include <cstdint>
#include <ctime>
#include <string>

namespace SwitchPlatform
{
// Called first in main(). Started from the Homebrew Menu (no arguments), it shows the ROM list, then
// sets up the arguments for the chosen ROM, its save and the settings. Returns false when there is
// nothing to play now (+ in the list, or the program is starting again to play the ROM).
bool Start(int& argc, char**& argv);

// The pause menu's way back: the program starts again with the ROM list once it ends.
void BackToList();

// Called once the game has run a few seconds: a start with the JIT worked, so the next one
// uses it again (otherwise the next start falls back to the interpreter by itself).
void JitStarted();

// The console's own date and time, in the time zone set on it. False if it cannot be read.
bool LocalTime(int& year, int& month, int& day, int& hour, int& minute, int& second);
// Any saved POSIX UTC timestamp, using the console's configured time-zone rule.
bool LocalCalendar(int64_t timestamp, std::tm& calendar);

// The thread for the emulation when frames are shown alongside it (main.cpp, emuthread.h):
// core 0, the main thread's priority and a stack as big as the main thread's. Then the main
// thread moves to core 2 (MoveMainThread). JoinThread waits for the thread's end.
bool StartThread(void (*entry)(void*), void* arg);
void JoinThread();
void MoveMainThread();

// Fast forward on the Switch (GitHub #227): the processor at 1785 MHz while it is on, the clock
// it had put back when it goes off. The Switch's standard 1020 MHz ran a DS game's frame in about
// 16 ms, so fast forward only reached normal speed.
void FastClock(bool on);
// While FastClock is on: puts the 1785 MHz back if the system has changed it (docking does).
void FastClockCheck();
// Called last.
void Finish();

// Ends the program at once (after Finish), for an exit that has got stuck.
[[noreturn]] void ForceExit();
}
#endif
