// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

#include "BSScriptUtil.h"

#include "Addresses.h"

namespace Engine::BSScriptUtil
{
	using namespace RE;
	using namespace RE::BSScript;

	namespace
	{
		bool EqualsIgnoreCase(std::string_view a_lhs, std::string_view a_rhs) noexcept
		{
			if (a_lhs.size() != a_rhs.size()) {
				return false;
			}
			for (std::size_t i = 0; i < a_lhs.size(); ++i) {
				if (std::tolower(static_cast<unsigned char>(a_lhs[i])) !=
					std::tolower(static_cast<unsigned char>(a_rhs[i]))) {
					return false;
				}
			}
			return true;
		}
	}

	void PostStackError(
		Internal::VirtualMachine* a_vm,
		const Stack*              a_stack,
		ErrorLogger::Severity     a_severity,
		std::string               a_message)
	{
		if (!a_vm) {
			return;
		}
		const SimpleCachedErrorMessage cached{ std::move(a_message) };
		if (a_stack) {
			a_vm->PostCachedErrorToLogger(cached, a_stack->stackID, a_severity);
		} else {
			a_vm->PostCachedErrorToLogger(cached, a_severity);
		}
	}

	void PostVMMessage(
		Internal::VirtualMachine* a_vm,
		ErrorLogger::Severity     a_severity,
		std::string               a_message)
	{
		if (!a_vm) {
			return;
		}
		const SimpleCachedErrorMessage cached{ std::move(a_message) };
		a_vm->PostCachedErrorToLogger(cached, a_severity);
	}

	std::string TypeInfoToString(const TypeInfo& a_type)
	{
		const auto raw = a_type.GetRawType();
		switch (raw) {
		case TypeInfo::RawType::kNone:
			return "None";
		case TypeInfo::RawType::kObject:
			if (const auto* objType = a_type.GetObjectTypeInfo()) {
				return objType->name.c_str();
			}
			return "ScriptObject";
		case TypeInfo::RawType::kString:
			return "String";
		case TypeInfo::RawType::kInt:
			return "Int";
		case TypeInfo::RawType::kFloat:
			return "Float";
		case TypeInfo::RawType::kBool:
			return "Bool";
		case TypeInfo::RawType::kVar:
			return "Var";
		case TypeInfo::RawType::kStruct:
			if (const auto* structType = a_type.GetStructTypeInfo()) {
				return structType->name.c_str();
			}
			return "Struct";
		case TypeInfo::RawType::kArrayObject:
			if (const auto* objType = a_type.GetObjectTypeInfo()) {
				return std::string(objType->name.c_str()) + "[]";
			}
			return "ScriptObject[]";
		case TypeInfo::RawType::kArrayString:
			return "String[]";
		case TypeInfo::RawType::kArrayInt:
			return "Int[]";
		case TypeInfo::RawType::kArrayFloat:
			return "Float[]";
		case TypeInfo::RawType::kArrayBool:
			return "Bool[]";
		case TypeInfo::RawType::kArrayVar:
			return "Var[]";
		case TypeInfo::RawType::kArrayStruct:
			if (const auto* structType = a_type.GetStructTypeInfo()) {
				return std::string(structType->name.c_str()) + "[]";
			}
			return "Struct[]";
		default:
			return "Unknown";
		}
	}

	std::string ConvertFunctionToString(const IFunction* a_func)
	{
		if (!a_func) {
			return "<null>";
		}

		std::string out;
		out += a_func->GetObjectTypeName().c_str();
		out += '.';
		out += a_func->GetName().c_str();
		out += '(';

		const auto count = a_func->GetParamCount();
		for (std::uint32_t i = 0; i < count; ++i) {
			if (i > 0) {
				out += ',';
			}
			BSFixedString paramName;
			TypeInfo      paramType{};
			a_func->GetParam(i, paramName, paramType);
			out += TypeInfoToString(paramType);
			out += ' ';
			out += paramName.c_str();
		}

		out += ')';
		return out;
	}

	std::string ConvertArgsToTypesAsString(const BSScrapArray<Variable>& a_args)
	{
		std::string out = "(";
		for (std::uint32_t i = 0; i < a_args.size(); ++i) {
			if (i > 0) {
				out += ',';
			}
			const auto& arg = a_args[i];
			if (arg.is<Object>()) {
				if (const auto obj = get<Object>(arg); obj && obj->type) {
					out += obj->type->name.c_str();
				} else {
					out += TypeInfoToString(arg.GetType());
				}
			} else if (arg.is<Struct>()) {
				if (const auto st = get<Struct>(arg); st && st->type) {
					out += st->type->name.c_str();
				} else {
					out += TypeInfoToString(arg.GetType());
				}
			} else if (arg.is<Array>()) {
				if (const auto arr = get<Array>(arg)) {
					auto elemType = arr->elementType;
					elemType.SetArray(true);
					out += TypeInfoToString(elemType);
				} else {
					out += TypeInfoToString(arg.GetType());
				}
			} else {
				out += TypeInfoToString(arg.GetType());
			}
		}
		out += ')';
		return out;
	}

	bool ExchangeObjectLock(Stack* a_stack, Object* a_current, Object* a_next)
	{
		if (a_current == a_next) {
			return true;
		}
		if (a_current != nullptr) {
			Addresses::ObjectUnlockForRunning(a_current, a_stack);
		}
		return a_next == nullptr || Addresses::ObjectTryLockForRunning(a_next, a_stack);
	}

	bool ValidateSignatureAndFixupNones(
		const BSTSmartPointer<IFunction>& a_func,
		BSScrapArray<Variable>&           a_args,
		Internal::VirtualMachine*         a_vm,
		const Stack*                      a_stack)
	{
		// Delegate validation & fixup directly to Fallout 4's native validator so all FO4-specific
		// Var, Var[], Struct, Struct[], ScriptObject, Array, and None conversions match vanilla 100%.
		char errBuf[1024];
		errBuf[0] = '\0';
		if (Addresses::ValidateSignatureAndFixupNonesNative(a_func, a_args, errBuf, static_cast<std::uint32_t>(sizeof(errBuf)))) {
			if (errBuf[0] != '\0') {
				PostStackError(a_vm, a_stack, ErrorLogger::Severity::kWarning, errBuf);
			}
			return true;
		}

		PostStackErrorLazy(
			a_vm,
			a_stack,
			ErrorLogger::Severity::kError,
			[&]() {
				return std::format("Function {} received incompatible args. Received arg types {}",
					ConvertFunctionToString(a_func.get()),
					ConvertArgsToTypesAsString(a_args));
			});
		return false;
	}

	bool IsUsedForPolling(const IFunction* a_func)
	{
		if (!a_func || !a_func->GetIsNative()) {
			return false;
		}

		// Native reader functions commonly polled immediately after starting an async game action.
		// Keeping these one frame apart prevents update-window bursts from reading pre-transition state.
		static constexpr std::pair<std::string_view, std::string_view> kPollingFunctions[] = {
			{ "UI", "IsMenuOpen" },
			{ "Utility", "IsInMenuMode" },
			{ "ObjectReference", "IsInDialogueWithPlayer" },
			{ "ObjectReference", "GetAnimationVariableBool" },
			{ "ObjectReference", "GetAnimationVariableInt" },
			{ "ObjectReference", "GetAnimationVariableFloat" },
			{ "ObjectReference", "GetOpenState" },
			{ "Scene", "IsPlaying" },
			{ "Actor", "IsInDialogueWithPlayer" },
			{ "Actor", "GetSitState" },
			{ "Actor", "GetSleepState" },
			{ "Actor", "IsWeaponDrawn" },
		};

		const std::string_view objName{ a_func->GetObjectTypeName().c_str() };
		const std::string_view fnName{ a_func->GetName().c_str() };
		for (const auto& [cls, fn] : kPollingFunctions) {
			if (EqualsIgnoreCase(objName, cls) && EqualsIgnoreCase(fnName, fn)) {
				return true;
			}
		}
		return false;
	}

	bool QueuesDeferredConsoleCommand(const IFunction* a_func)
	{
		if (!a_func || !a_func->GetIsNative()) {
			return false;
		}

		const std::string_view fnName{ a_func->GetName().c_str() };
		return EqualsIgnoreCase(fnName, "ExecuteCommand") ||
		       EqualsIgnoreCase(fnName, "ExecuteConsoleCommand") ||
		       EqualsIgnoreCase(fnName, "RunConsoleCommand") ||
		       EqualsIgnoreCase(fnName, "SendConsoleCommand");
	}

	bool QueuesDeferredMainThreadWork(const IFunction* a_func)
	{
		if (!a_func || !a_func->GetIsNative() || a_func->CanBeCalledFromTasklets()) {
			return false;
		}

		const std::string_view objName{ a_func->GetObjectTypeName().c_str() };
		const std::string_view fnName{ a_func->GetName().c_str() };

		if (EqualsIgnoreCase(objName, "Game")) {
			if (EqualsIgnoreCase(fnName, "ForceFirstPerson") ||
				EqualsIgnoreCase(fnName, "ForceThirdPerson")) {
				return true;
			}
		}

		return false;
	}
}
