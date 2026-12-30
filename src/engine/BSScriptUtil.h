// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Engine::BSScriptUtil
{
	// Concrete ICachedErrorMessage for posting formatted strings to Fallout 4's ErrorLogger.
	class SimpleCachedErrorMessage final : public RE::BSScript::ICachedErrorMessage
	{
	public:
		explicit SimpleCachedErrorMessage(std::string a_msg) : msg_(std::move(a_msg)) {}

		void GetErrorMsg(RE::BSFixedString& a_message) const override
		{
			a_message = msg_;
		}

	private:
		std::string msg_;
	};

	// Lazy ICachedErrorMessage that only formats the error string if ErrorLogger actually consumes it
	// (i.e. Papyrus logging is enabled or a LogEvent sink requests the message text).
	template <class FormatFn>
	class LazyCachedErrorMessage final : public RE::BSScript::ICachedErrorMessage
	{
	public:
		explicit LazyCachedErrorMessage(FormatFn a_fn) : fn_(std::move(a_fn)) {}

		void GetErrorMsg(RE::BSFixedString& a_message) const override
		{
			a_message = fn_();
		}

	private:
		FormatFn fn_;
	};

	template <class FormatFn>
	void PostStackErrorLazy(
		RE::BSScript::Internal::VirtualMachine* a_vm,
		const RE::BSScript::Stack*              a_stack,
		RE::BSScript::ErrorLogger::Severity     a_severity,
		FormatFn&&                              a_formatFn)
	{
		if (!a_vm) {
			return;
		}
		const LazyCachedErrorMessage<std::decay_t<FormatFn>> cached{ std::forward<FormatFn>(a_formatFn) };
		if (a_stack) {
			a_vm->PostCachedErrorToLogger(cached, a_stack->stackID, a_severity);
		} else {
			a_vm->PostCachedErrorToLogger(cached, a_severity);
		}
	}

	// Object lockStructure bit encoding (verified from Object::TryLockForRunning / UnlockForRunning).
	inline bool IsObjectPendingReset(const RE::BSScript::Object* a_obj) noexcept
	{
		return a_obj != nullptr && (reinterpret_cast<std::uintptr_t>(a_obj->lockStructure) & 1u) != 0;
	}

	inline RE::BSScript::Stack* GetObjectOwningStack(const RE::BSScript::Object* a_obj) noexcept
	{
		if (!a_obj) {
			return nullptr;
		}
		return reinterpret_cast<RE::BSScript::Stack*>(
			reinterpret_cast<std::uintptr_t>(a_obj->lockStructure) & ~std::uintptr_t{ 1 });
	}

	inline bool IsObjectFreeToLock(const RE::BSScript::Object* a_obj) noexcept
	{
		return a_obj != nullptr && !IsObjectPendingReset(a_obj) && GetObjectOwningStack(a_obj) == nullptr;
	}

	// Fallout 4 Stack::StackType values (verified from VirtualMachine::AttemptFunctionReturn +0x2b8..+0x309).
	inline constexpr auto kStackTypeNormal = static_cast<RE::BSScript::Stack::StackType>(0);
	inline constexpr auto kStackTypePropertyInitialize = static_cast<RE::BSScript::Stack::StackType>(1);
	inline constexpr auto kStackTypeInitialize = static_cast<RE::BSScript::Stack::StackType>(2);

	void PostStackError(
		RE::BSScript::Internal::VirtualMachine* a_vm,
		const RE::BSScript::Stack*              a_stack,
		RE::BSScript::ErrorLogger::Severity     a_severity,
		std::string                             a_message);

	void PostVMMessage(
		RE::BSScript::Internal::VirtualMachine* a_vm,
		RE::BSScript::ErrorLogger::Severity     a_severity,
		std::string                             a_message);

	std::string TypeInfoToString(const RE::BSScript::TypeInfo& a_type);
	std::string ConvertFunctionToString(const RE::BSScript::IFunction* a_func);
	std::string ConvertArgsToTypesAsString(const RE::BSScrapArray<RE::BSScript::Variable>& a_args);

	bool ExchangeObjectLock(RE::BSScript::Stack* a_stack, RE::BSScript::Object* a_current, RE::BSScript::Object* a_next);

	// Validates argument count & types, performs Fallout 4 None-to-typed-None and var fixups,
	// and logs a single detailed message naming the function signature and received argument types on mismatch.
	bool ValidateSignatureAndFixupNones(
		const RE::BSTSmartPointer<RE::BSScript::IFunction>& a_func,
		RE::BSScrapArray<RE::BSScript::Variable>&           a_args,
		RE::BSScript::Internal::VirtualMachine*             a_vm,
		const RE::BSScript::Stack*                          a_stack);

	// Returns true for native reader functions commonly polled immediately after starting an async game action.
	bool IsUsedForPolling(const RE::BSScript::IFunction* a_func);

	// Returns true for native console-command runners (such as ConsoleUtil.ExecuteCommand) that push commands into
	// Fallout 4's deferred console command queue to be drained later by Main::Update.
	bool QueuesDeferredConsoleCommand(const RE::BSScript::IFunction* a_func);

	// Returns true for native actions (such as Game.ForceFirstPerson/ForceThirdPerson) that enqueue single-frame
	// deferred work for the main loop to process after VirtualMachine::Update returns.
	bool QueuesDeferredMainThreadWork(const RE::BSScript::IFunction* a_func);
}
