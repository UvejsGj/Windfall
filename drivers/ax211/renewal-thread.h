// User-mode Windows callback harness only.
#pragma once
void TestPacketLock(int acquire);
void TestRenewLaunch(void (*run)(void));
void TestRenewPause(void);
int TestRenewJoin(void);
