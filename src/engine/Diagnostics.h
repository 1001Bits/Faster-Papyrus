// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Engine
{
	// Optional timing counters (bDiagnostics in OpenPapyrusF4.ini), summed between two log reports.
	struct Diagnostics
	{
		using Counter = std::atomic<std::uint64_t>;

		Counter updates{ 0 };
		Counter updateUs{ 0 };
		Counter heldUs{ 0 };      // calls held from the previous Update
		Counter resumeUs{ 0 };    // thaw, vanilla resume queue and parked-stack sweep
		Counter messageUs{ 0 };   // message queue and the update window
		Counter taskletPhaseUs{ 0 };  // the game's tasklet phase spent serving native calls
		Counter inlineNatives{ 0 };   // game natives run inline on workers during the tasklet phase
		Counter messageCallNs{ 0 };   // update thread: whole AttemptFunctionCall for queued call messages
		Counter messageCalls{ 0 };
		Counter messageReturnNs{ 0 }; // update thread: AttemptFunctionReturn for queued return messages
		Counter messageReturns{ 0 };
		Counter windowCallNs{ 0 };    // update thread: native Call for handed-over requests
		Counter nativeCallNs{ 0 };    // update thread: native Call alone inside message calls
		Counter nativeCalls{ 0 };
		Counter tasksToJobsCalls{ 0 };
		Counter phaseJobsAdded{ 0 };
		Counter phaseRuns{ 0 };
		Counter phaseEndedNoWork{ 0 };
		Counter parkedTaskletPhase{ 0 };
		Counter phaseResumed{ 0 };
		Counter phaseFallbackResumed{ 0 };  // taken by Update because no tasklet phase ran since the last one
		Counter heldRun{ 0 };
		Counter parkedNextUpdate{ 0 };
		Counter parkedOther{ 0 };
		Counter windowServed{ 0 };
		Counter windowNotRun{ 0 };
		Counter windowWaitUs{ 0 };
		Counter windowWaitMaxUs{ 0 };
		Counter toMessageQueue{ 0 };  // native calls from workers queued as messages because the window was closed
		Counter messagesRun{ 0 };
		// Update-thread native calls, step by step: call info, lock exchange, lookup, argument check, frame, return.
		Counter stepCalls{ 0 };
		Counter stepQueryNs{ 0 };
		Counter stepLockNs{ 0 };
		Counter stepLookupNs{ 0 };
		Counter stepCheckNs{ 0 };
		Counter stepFrameNs{ 0 };
		Counter stepReturnNs{ 0 };
		Counter popNs{ 0 };
		Counter pops{ 0 };
		Counter preparedHeld{ 0 };  // native calls read and checked on workers for the update thread
		Counter preparedRun{ 0 };
		Counter preparedNs{ 0 };    // update thread: whole run of a prepared call

		static void Max(Counter& a_counter, std::uint64_t a_value) noexcept
		{
			auto current = a_counter.load(std::memory_order_relaxed);
			while (a_value > current && !a_counter.compare_exchange_weak(current, a_value, std::memory_order_relaxed)) {
			}
		}

		static std::uint64_t Take(Counter& a_counter) noexcept { return a_counter.exchange(0, std::memory_order_relaxed); }
	};
}
