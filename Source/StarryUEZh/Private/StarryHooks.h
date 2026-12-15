// Copyright 2026 StarGame. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

namespace StarryHooks
{
	/** Install every available display/search hook. Safe to call once. */
	bool Install();

	/** Remove all installed hooks. */
	void Uninstall();

	/** Ask all Slate text blocks to rebuild their layouts on the next pass. */
	void RequestRefresh();

	/** Whether the Niagara hooks were installed. */
	bool HasNiagaraHooks();

	/** Debug counters for the plain-text marshaller hook. */
	void GetSetTextStats(int64& OutCalls, int64& OutHits);

	/** Write all un-translated display strings seen so far to Saved/StarryUEZh/gaps.tsv. */
	void DumpGaps();

	/** Scan material expressions, UFunctions, enums and properties; write harvest.tsv.
	 *  Blocking variant kept for command-line automation. */
	void HarvestStatic();

	/** Start the same scan as an incremental ticker job (a few ms per frame).
	 *  Returns false when a scan is already running. */
	bool StartHarvest();

	/** Ask the running scan to stop; it unwinds on the next tick. */
	void CancelHarvest();

	/** Whether the incremental scan is currently running. */
	bool IsHarvesting();

	/** Whether the last finished scan was cancelled by the user. */
	bool WasLastHarvestCancelled();

	/** Number of unique entries written by the last finished scan. */
	int32 GetLastHarvestCount();

	/** Overall progress 0..1 of the running (or last finished) scan. */
	float GetHarvestProgress();

	/** Status line such as "正在扫描词条：函数（1200 / 24000）". */
	FString GetHarvestStatusText();
}
