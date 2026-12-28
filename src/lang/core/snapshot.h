// How the indexer replaces the current Snapshot (index.cpp).
#pragma once
#include "store.h"

namespace lang::core {
// Another folder: nothing is known of it yet.
void Publish(const wstring& root, const Entries& entries);
// A segment was found damaged (Segment::damaged says which): g_onDamage runs on the UI thread, once until g_damageSeen is
// reset.
void ReportDamage();
extern std::atomic<bool> g_damageSeen;
extern void (*g_onDamage)();
// Gives the pages of all mapped segments back once no fuzzy search ran for a while.
void TrimSoon();
void TrimNow();
// Test: reads every table of the current segments and compares them with each other. "" when all is right.
string CheckTables();
}  // namespace lang::core
