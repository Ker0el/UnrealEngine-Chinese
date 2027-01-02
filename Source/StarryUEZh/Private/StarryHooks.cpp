// Copyright 2026 StarGame. All Rights Reserved.

#include "StarryHooks.h"

#include "StarryDictionary.h"
#include "StarryUEZh.h"
#include "Runtime/Launch/Resources/Version.h"

#include "Containers/Ticker.h"
#include "AnimStateNode.h"
#include "AnimStateNodeBase.h"
#include "AnimStateTransitionNode.h"
#include "Animation/AnimBlueprint.h"
#include "Animation/Skeleton.h"
#include "AnimationStateMachineGraph.h"
#include "EdGraph/EdGraphSchema.h"
#include "Fonts/FontMeasure.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Text/PlainTextLayoutMarshaller.h"
#include "Framework/Text/TextLayout.h"
#include "HAL/FileManager.h"
#include "Interfaces/IPluginManager.h"
#include "HAL/PlatformProcess.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunction.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "K2Node_CallFunction.h"
#include "NiagaraActions.h"
#include "ObjectTools.h"
#include "Rendering/DrawElements.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"
#include "Widgets/Text/SlateTextBlockLayout.h"

#include "Windows/WindowsHWrapper.h"
#include "Windows/AllowWindowsPlatformTypes.h"

// Detours uses the Windows SDK architecture macros; MSVC itself only defines
// _M_X64 / _M_AMD64, so define the one Detours looks for.
#if PLATFORM_WINDOWS && PLATFORM_64BITS && !defined(_AMD64_)
#define _AMD64_
#endif

THIRD_PARTY_INCLUDES_START
#include <detours/detours.h>
THIRD_PARTY_INCLUDES_END

#include "Windows/HideWindowsPlatformTypes.h"

namespace
{
	// ---------------------------------------------------------------------
	// Mangled exports (UE 5.8, Win64 editor).
	// ---------------------------------------------------------------------
	const TCHAR* Export_SetText =
		TEXT("?SetText@FPlainTextLayoutMarshaller@@UEAAXAEBVFString@@AEAVFTextLayout@@@Z");
	// 5.0 - 5.2 only have the ComputeDesiredSize overload that also takes the
	// text block style. The two argument form appears in 5.3.
#if ENGINE_MAJOR_VERSION > 5 || ENGINE_MINOR_VERSION >= 3
	const TCHAR* Export_ComputeDesiredSize =
		TEXT("?ComputeDesiredSize@FSlateTextBlockLayout@@QEAA?AU?$TVector2@N@Math@UE@@AEBUFWidgetDesiredSizeArgs@1@M@Z");
#else
	const TCHAR* Export_ComputeDesiredSize =
		TEXT("?ComputeDesiredSize@FSlateTextBlockLayout@@QEAA?AU?$TVector2@N@Math@UE@@AEBUFWidgetDesiredSizeArgs@1@MAEBUFTextBlockStyle@@@Z");
#endif
	// 5.2 moved the return type to FDeprecateSlateVector2D and dropped the
	// virtual qualifier. 5.0 / 5.1 still return FVector2D from a virtual
	// function, so the mangled name differs in both the qualifier and the type.
#if ENGINE_MAJOR_VERSION > 5 || ENGINE_MINOR_VERSION >= 2
	const TCHAR* Export_MeasureText =
		TEXT("?Measure@FSlateFontMeasure@@QEBA?AUFDeprecateSlateVector2D@@AEBVFText@@AEBUFSlateFontInfo@@M@Z");
#else
	const TCHAR* Export_MeasureText =
		TEXT("?Measure@FSlateFontMeasure@@UEBA?AU?$TVector2@N@Math@UE@@AEBVFText@@AEBUFSlateFontInfo@@M@Z");
#endif
	const TCHAR* Export_MakeText =
		TEXT("?MakeText@FSlateDrawElement@@SAXAEAVFSlateWindowElementList@@IAEBUFPaintGeometry@@AEBVFString@@AEBUFSlateFontInfo@@W4ESlateDrawEffect@@AEBUFLinearColor@@@Z");
	const TCHAR* Export_UpdateSearchData =
		TEXT("?UpdateSearchData@FEdGraphSchemaAction@@QEAAXVFText@@000@Z");
	const TCHAR* Export_NiagaraMatch =
		TEXT("?DoesItemMatchFilterText@FNiagaraEditorUtilities@@YA_NAEBVFText@@AEBV?$TSharedPtr@UFNiagaraMenuAction_Generic@@$00@@@Z");
	const TCHAR* Export_NiagaraWeight =
		TEXT("?GetWeightForItem@FNiagaraEditorUtilities@@YAHAEBV?$TSharedPtr@UFNiagaraMenuAction_Generic@@$00@@VFName@@AEBV?$TArray@VFString@@V?$TSizedDefaultAllocator@$0CA@@@@@@Z");
	// UE 5.4 / 5.5 have no search profile argument at all.
	const TCHAR* Export_NiagaraWeightLegacy =
		TEXT("?GetWeightForItem@FNiagaraEditorUtilities@@YAHAEBV?$TSharedPtr@UFNiagaraMenuAction_Generic@@$00@@AEBV?$TArray@VFString@@V?$TSizedDefaultAllocator@$0CA@@@@@@Z");

	const TCHAR* Export_RichSetText =
		TEXT("?SetText@FRichTextLayoutMarshaller@@UEAAXAEBVFString@@AEAVFTextLayout@@@Z");

	using FSetTextFn = void (*)(void*, const FString&, FTextLayout&);
	// 5.0 / 5.1 measure into FVector2D, 5.2 and newer into
	// FDeprecateSlateVector2D (aliased as FDeprecateVector2DResult).
#if ENGINE_MAJOR_VERSION > 5 || ENGINE_MINOR_VERSION >= 2
	using FMeasureResult = UE::Slate::FDeprecateVector2DResult;
#else
	using FMeasureResult = FVector2D;
#endif
	// MSVC passes the hidden return buffer for a member function in RDX:
	//   RCX = this, RDX = return buffer, R8 = first arg, ...
	// A function that returns a class by value must also hand that buffer back
	// in RAX. Callers such as SSlowTaskWidget::GetMainTextFont() read the result
	// through that register, so a void hook leaves them with a stale pointer and
	// they crash on the next dereference.
#if ENGINE_MAJOR_VERSION > 5 || ENGINE_MINOR_VERSION >= 3
	using FComputeDesiredSizeFn = FVector2D* (*)(FSlateTextBlockLayout*, FVector2D*, const FSlateTextBlockLayout::FWidgetDesiredSizeArgs&, float);
#else
	using FComputeDesiredSizeFn = FVector2D* (*)(FSlateTextBlockLayout*, FVector2D*, const FSlateTextBlockLayout::FWidgetDesiredSizeArgs&, float, const FTextBlockStyle&);
#endif
	using FMeasureTextFn = FMeasureResult* (*)(const FSlateFontMeasure*, FMeasureResult*, const FText&, const FSlateFontInfo&, float);
	using FMakeTextFn = void (*)(FSlateWindowElementList&, uint32, const FPaintGeometry&, const FString&, const FSlateFontInfo&, ESlateDrawEffect, const FLinearColor&);
	using FUpdateSearchDataFn = void (*)(FEdGraphSchemaAction*, FText, FText, FText, FText);
	using FNiagaraMatchFn = bool (*)(const FText&, const TSharedPtr<FNiagaraMenuAction_Generic>&);
	using FNiagaraWeightFn = int32 (*)(const TSharedPtr<FNiagaraMenuAction_Generic>&, FName, const TArray<FString>&);
	using FNiagaraWeightLegacyFn = int32 (*)(const TSharedPtr<FNiagaraMenuAction_Generic>&, const TArray<FString>&);

	FSetTextFn Real_RichSetText = nullptr;
	FSetTextFn Real_SetText = nullptr;
	FComputeDesiredSizeFn Real_ComputeDesiredSize = nullptr;
	FMeasureTextFn Real_MeasureText = nullptr;
	FMakeTextFn Real_MakeText = nullptr;
	FUpdateSearchDataFn Real_UpdateSearchData = nullptr;
	FNiagaraMatchFn Real_NiagaraMatch = nullptr;
	FNiagaraWeightFn Real_NiagaraWeight = nullptr;
	FNiagaraWeightLegacyFn Real_NiagaraWeightLegacy = nullptr;

	std::atomic<bool> bRefreshPending{ false };
	bool bNiagaraHooksInstalled = false;

	// Diagnostics for the material/graph title investigation.
	int64 GSetTextCalls = 0;
	int64 GSetTextHits = 0;

	struct FGapRecord
	{
		int32 Count = 0;
		FString Window;
	};

	TMap<FString, FGapRecord> GGaps;
	FCriticalSection GGapLock;

	bool LooksLikeUiString(const FString& Text)
	{
		if (Text.Len() < 2 || Text.Len() > 120)
		{
			return false;
		}
		if (Text.Contains(TEXT("\n")) || Text.Contains(TEXT("\r")) || Text.Contains(TEXT("\t")))
		{
			return false;
		}
		if (Text.Contains(TEXT("/")) || Text.Contains(TEXT("\\")) || Text.Contains(TEXT("://")))
		{
			return false;
		}
		FString Trimmed = Text;
		Trimmed.TrimStartAndEndInline();
		if (Trimmed.Len() >= 20 && Trimmed.StartsWith(TEXT("sk-"), ESearchCase::IgnoreCase))
		{
			return false;
		}
		if (Trimmed.Contains(TEXT("Bearer "), ESearchCase::IgnoreCase))
		{
			return false;
		}
		{
			bool bHasSpace = false;
			bool bHasDigit = false;
			bool bHasLetter = false;
			for (const TCHAR C : Trimmed)
			{
				bHasSpace |= FChar::IsWhitespace(C);
				bHasDigit |= FChar::IsDigit(C);
				bHasLetter |= FChar::IsAlpha(C);
			}
			if (!bHasSpace && bHasDigit && bHasLetter && Trimmed.Len() >= 20)
			{
				return false;
			}
		}
		bool bHasAlpha = false;
		for (const TCHAR C : Text)
		{
			if (C > 127)
			{
				return false;
			}
			bHasAlpha |= FChar::IsAlpha(C);
			if (!FChar::IsPrint(C))
			{
				return false;
			}
		}
		return bHasAlpha;
	}

	void AddGap(const FString& Text)
	{
		if (!LooksLikeUiString(Text))
		{
			return;
		}

		// Scan categories (UEnum:..., NiagaraDescription:...) are labels this
		// plugin renders in its own panel, not UI copy. They would otherwise
		// flood the gap report whenever the panel is in front.
		static const TCHAR* CategoryPrefixes[] = {
			TEXT("UEnum:"), TEXT("UClass:"), TEXT("UFunctionTooltip:"),
			TEXT("PropertyTooltip:"), TEXT("NiagaraDescription:"),
			TEXT("MaterialDescription:"), TEXT("PluginDescription:"),
			TEXT("AssetDescription:")
		};
		for (const TCHAR* Prefix : CategoryPrefixes)
		{
			if (Text.StartsWith(Prefix, ESearchCase::CaseSensitive))
			{
				return;
			}
		}

		TCHAR Title[256] = { 0 };
		::GetWindowTextW(::GetForegroundWindow(), Title, UE_ARRAY_COUNT(Title));
		const FString Window(Title);

		// Never report text drawn by our own panel: it shows source strings
		// verbatim, so every row would look like a missing translation.
		if (Window.Contains(TEXT("星空汉化")))
		{
			return;
		}
		if (FStarryDictionary::Get().IsProtectedName(Text))
		{
			return;
		}

		FScopeLock Lock(&GGapLock);
		FGapRecord& Record = GGaps.FindOrAdd(Text);
		++Record.Count;
		if (!Window.IsEmpty())
		{
			Record.Window = Window;
		}
	}

	struct FHookRecord
	{
		void** RealSlot = nullptr;
		void* Hook = nullptr;
	};
	TArray<FHookRecord> InstalledHooks;

	void* FindExport(const TCHAR* ModuleName, const TCHAR* ExportName)
	{
		FString ModulePath = FModuleManager::Get().GetModuleFilename(FName(ModuleName));
		void* Handle = nullptr;
		if (!ModulePath.IsEmpty())
		{
			Handle = FPlatformProcess::GetDllHandle(*ModulePath);
		}
		if (!Handle)
		{
			const FString Fallback = FString::Printf(TEXT("UnrealEditor-%s.dll"), ModuleName);
			Handle = FPlatformProcess::GetDllHandle(*Fallback);
		}
		if (!Handle)
		{
			return nullptr;
		}
		return FPlatformProcess::GetDllExport(Handle, ExportName);
	}

	// IAssetRegistry::GetAssetsByClass takes a class path in 5.1 and newer, and
	// a plain class name before that. UClass has no GetClassPathName in 5.0.
#if ENGINE_MAJOR_VERSION > 5 || ENGINE_MINOR_VERSION >= 1
	using FAssetClassQuery = FTopLevelAssetPath;
	FORCEINLINE FAssetClassQuery MakeAssetClassQuery(const UClass* Class)
	{
		return Class->GetClassPathName();
	}
#else
	using FAssetClassQuery = FName;
	FORCEINLINE FAssetClassQuery MakeAssetClassQuery(const UClass* Class)
	{
		return Class->GetFName();
	}
#endif

	bool InstallOne(const TCHAR* ModuleName, const TCHAR* ExportName, void* Hook, void** RealSlot, const TCHAR* Label)
	{
		void* Target = FindExport(ModuleName, ExportName);
		if (!Target)
		{
			UE_LOG(LogStarryUEZh, Warning, TEXT("未找到导出：%s（%s）"), Label, ModuleName);
			return false;
		}

		*RealSlot = Target;
		if (DetourTransactionBegin() != NO_ERROR)
		{
			UE_LOG(LogStarryUEZh, Warning, TEXT("DetourTransactionBegin 失败：%s"), Label);
			*RealSlot = nullptr;
			return false;
		}
		DetourUpdateThread(GetCurrentThread());

		const LONG AttachResult = DetourAttach(reinterpret_cast<PVOID*>(RealSlot), Hook);
		if (AttachResult != NO_ERROR)
		{
			DetourTransactionAbort();
			*RealSlot = nullptr;
			UE_LOG(LogStarryUEZh, Warning, TEXT("DetourAttach 失败：%s（%d）"), Label, AttachResult);
			return false;
		}

		const LONG CommitResult = DetourTransactionCommit();
		if (CommitResult != NO_ERROR)
		{
			*RealSlot = nullptr;
			UE_LOG(LogStarryUEZh, Warning, TEXT("DetourTransactionCommit 失败：%s（%d）"), Label, CommitResult);
			return false;
		}

		InstalledHooks.Add({ RealSlot, Hook });
		UE_LOG(LogStarryUEZh, Log, TEXT("已挂载：%s"), Label);
		return true;
	}

	void LogSetTextVTable()
	{
		// Verify that the address we detoured is the one the virtual dispatch
		// actually uses. If these differ, patching the export has no effect.
		TSharedRef<FPlainTextLayoutMarshaller> Probe = FPlainTextLayoutMarshaller::Create();
		void** VTable = *reinterpret_cast<void***>(&Probe.Get());
		void* Target = FindExport(TEXT("Slate"), Export_SetText);
		UE_LOG(LogStarryUEZh, Log, TEXT("SetText 诊断：导出地址=%p，探测对象 vtable=%p"), Target, VTable);
		bool bFound = false;
		for (int32 Index = 0; Index < 12; ++Index)
		{
			UE_LOG(LogStarryUEZh, Log, TEXT("  vtable[%d]=%p%s"), Index, VTable[Index],
				VTable[Index] == Target ? TEXT("  <== 与导出地址相同") : TEXT(""));
			bFound |= (VTable[Index] == Target);
		}
		if (!bFound)
		{
			UE_LOG(LogStarryUEZh, Warning, TEXT("SetText 诊断：vtable 中找不到导出地址，虚拟调用不会经过我们的钩子"));
		}
	}

	// ---------------------------------------------------------------------
	// Display layer
	// ---------------------------------------------------------------------

	void Hook_SetText(void* This, const FString& SourceString, FTextLayout& TargetLayout)
	{
		if (Real_SetText)
		{
			++GSetTextCalls;
			FString Translated;
			const bool bHit = FStarryDictionary::Get().TranslateMultilineDisplay(SourceString, Translated);
			if (bHit)
			{
				++GSetTextHits;
			}
			else if (FStarryDictionary::Get().IsEnabled())
			{
				AddGap(SourceString);
			}

			if (bHit)
			{
				Real_SetText(This, Translated, TargetLayout);
				return;
			}
			Real_SetText(This, SourceString, TargetLayout);
		}
	}

	FString TranslateRichText(const FString& Source)
	{
		FString Result;
		Result.Reserve(Source.Len());
		bool bAny = false;
		int32 Index = 0;
		while (Index < Source.Len())
		{
			if (Source[Index] == TEXT('<'))
			{
				const int32 TagEnd = Source.Find(TEXT(">"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Index);
				if (TagEnd != INDEX_NONE)
				{
					Result += Source.Mid(Index, TagEnd - Index + 1);
					Index = TagEnd + 1;
					continue;
				}
			}

			const int32 NextTag = Source.Find(TEXT("<"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Index);
			const FString Segment = (NextTag == INDEX_NONE) ? Source.Mid(Index) : Source.Mid(Index, NextTag - Index);
			FString Translated;
			if (FStarryDictionary::Get().TranslateMultilineDisplay(Segment, Translated))
			{
				Result += Translated;
				bAny = true;
			}
			else
			{
				Result += Segment;
			}
			Index = (NextTag == INDEX_NONE) ? Source.Len() : NextTag;
		}
		return bAny ? Result : Source;
	}

	void Hook_RichSetText(void* This, const FString& SourceString, FTextLayout& TargetLayout)
	{
		if (Real_RichSetText)
		{
			Real_RichSetText(This, TranslateRichText(SourceString), TargetLayout);
		}
	}

#if ENGINE_MAJOR_VERSION > 5 || ENGINE_MINOR_VERSION >= 3
	FVector2D* Hook_ComputeDesiredSize(FSlateTextBlockLayout* This, FVector2D* OutResult,
		const FSlateTextBlockLayout::FWidgetDesiredSizeArgs& Args, float Scale)
	{
		if (bRefreshPending.load(std::memory_order_relaxed))
		{
			This->DirtyContent();
		}
		if (Real_ComputeDesiredSize)
		{
			return Real_ComputeDesiredSize(This, OutResult, Args, Scale);
		}
		if (OutResult)
		{
			*OutResult = FVector2D::ZeroVector;
		}
		return OutResult;
	}
#else
	FVector2D* Hook_ComputeDesiredSize(FSlateTextBlockLayout* This, FVector2D* OutResult,
		const FSlateTextBlockLayout::FWidgetDesiredSizeArgs& Args, float Scale, const FTextBlockStyle& Style)
	{
		if (bRefreshPending.load(std::memory_order_relaxed))
		{
			This->DirtyContent();
		}
		if (Real_ComputeDesiredSize)
		{
			return Real_ComputeDesiredSize(This, OutResult, Args, Scale, Style);
		}
		if (OutResult)
		{
			*OutResult = FVector2D::ZeroVector;
		}
		return OutResult;
	}
#endif

	FMeasureResult* Hook_MeasureText(const FSlateFontMeasure* This, FMeasureResult* OutResult,
		const FText& Text, const FSlateFontInfo& FontInfo, float FontScale)
	{
		if (Real_MeasureText)
		{
			FString Translated;
			if (FStarryDictionary::Get().TranslateDisplay(Text.ToString(), Translated))
			{
				const FText TranslatedText = FText::FromString(MoveTemp(Translated));
				return Real_MeasureText(This, OutResult, TranslatedText, FontInfo, FontScale);
			}
			return Real_MeasureText(This, OutResult, Text, FontInfo, FontScale);
		}
		if (OutResult)
		{
			*OutResult = FMeasureResult(0.0f, 0.0f);
		}
		return OutResult;
	}

	void Hook_MakeText(FSlateWindowElementList& ElementList, uint32 InLayer, const FPaintGeometry& PaintGeometry,
		const FString& InText, const FSlateFontInfo& FontInfo, ESlateDrawEffect DrawEffects, const FLinearColor& Tint)
	{
		if (Real_MakeText)
		{
			FString Translated;
			if (FStarryDictionary::Get().TranslateMultilineDisplay(InText, Translated))
			{
				Real_MakeText(ElementList, InLayer, PaintGeometry, Translated, FontInfo, DrawEffects, Tint);
				return;
			}
			Real_MakeText(ElementList, InLayer, PaintGeometry, InText, FontInfo, DrawEffects, Tint);
		}
	}

	// ---------------------------------------------------------------------
	// Search layer
	// ---------------------------------------------------------------------

	void AddUniqueTerm(FString& Combined, const FString& Term)
	{
		if (Term.IsEmpty())
		{
			return;
		}
		if (Combined.Contains(Term, ESearchCase::CaseSensitive))
		{
			return;
		}
		if (!Combined.IsEmpty())
		{
			Combined += TEXT(" ");
		}
		Combined += Term;
	}

	void AddTranslatedTerm(FString& Combined, const FString& Source)
	{
		if (Source.IsEmpty())
		{
			return;
		}

		FString Translated;
		if (FStarryDictionary::Get().Translate(Source, Translated))
		{
			AddUniqueTerm(Combined, Translated);
			return;
		}

		// Strings such as "Cast To {TargetName}" or "Add {Name} node here".
		int32 BraceIndex = INDEX_NONE;
		if (Source.FindChar(TEXT('{'), BraceIndex) && BraceIndex > 1)
		{
			if (FStarryDictionary::Get().Translate(Source.Left(BraceIndex).TrimEnd(), Translated))
			{
				AddUniqueTerm(Combined, Translated);
			}
		}
	}

	void Hook_UpdateSearchData(FEdGraphSchemaAction* This, FText NewMenuDescription, FText NewToolTipDescription, FText NewCategory, FText NewKeywords)
	{
		if (FStarryDictionary::Get().IsEnabled())
		{
			const FString OriginalKeywords = NewKeywords.ToString();
			FString Combined = OriginalKeywords;

			AddTranslatedTerm(Combined, NewMenuDescription.ToString());
			AddTranslatedTerm(Combined, NewMenuDescription.BuildSourceString());
			AddTranslatedTerm(Combined, NewCategory.ToString());
			AddTranslatedTerm(Combined, NewCategory.BuildSourceString());
			AddTranslatedTerm(Combined, NewKeywords.ToString());
			AddTranslatedTerm(Combined, NewKeywords.BuildSourceString());

			TArray<FString> CategoryParts;
			NewCategory.ToString().ParseIntoArray(CategoryParts, TEXT("|"), true);
			for (const FString& Part : CategoryParts)
			{
				AddTranslatedTerm(Combined, Part.TrimStartAndEnd());
			}

			if (Combined != OriginalKeywords && Combined.Len() <= 4096)
			{
				NewKeywords = FText::FromString(MoveTemp(Combined));
			}
		}

		if (Real_UpdateSearchData)
		{
			Real_UpdateSearchData(This, MoveTemp(NewMenuDescription), MoveTemp(NewToolTipDescription), MoveTemp(NewCategory), MoveTemp(NewKeywords));
		}
	}

	// ---------------------------------------------------------------------
	// Niagara search
	// ---------------------------------------------------------------------

	bool AnyTermIsChinese(const TArray<FString>& Terms)
	{
		for (const FString& Term : Terms)
		{
			if (FStarryDictionary::ContainsNonAscii(Term))
			{
				return true;
			}
		}
		return false;
	}

	bool ChineseTermsMatch(const TSharedPtr<FNiagaraMenuAction_Generic>& Item, const TArray<FString>& Terms)
	{
		if (!Item.IsValid() || Terms.Num() == 0)
		{
			return false;
		}

		TArray<FString> Haystack;
		auto AddTranslated = [&Haystack](const FString& Source)
		{
			FString Translated;
			if (FStarryDictionary::Get().Translate(Source, Translated))
			{
				Haystack.Add(MoveTemp(Translated));
			}
		};

		AddTranslated(Item->DisplayName.ToString());
		AddTranslated(Item->Keywords.ToString());
		for (const FString& Category : Item->Categories)
		{
			AddTranslated(Category);
		}

		if (Haystack.Num() == 0)
		{
			return false;
		}

		for (const FString& Term : Terms)
		{
			bool bFound = false;
			for (const FString& Hay : Haystack)
			{
				if (Hay.Contains(Term, ESearchCase::IgnoreCase))
				{
					bFound = true;
					break;
				}
			}
			if (!bFound)
			{
				return false;
			}
		}
		return true;
	}

	bool Hook_NiagaraMatch(const FText& FilterText, const TSharedPtr<FNiagaraMenuAction_Generic>& Item)
	{
		if (Real_NiagaraMatch && Real_NiagaraMatch(FilterText, Item))
		{
			return true;
		}
		if (!FStarryDictionary::Get().IsEnabled())
		{
			return false;
		}

		const FString Filter = FilterText.ToString();
		if (!FStarryDictionary::ContainsNonAscii(Filter))
		{
			return false;
		}

		TArray<FString> Terms;
		Filter.ParseIntoArray(Terms, TEXT(" "), true);
		return ChineseTermsMatch(Item, Terms);
	}

	int32 Hook_NiagaraWeight(const TSharedPtr<FNiagaraMenuAction_Generic>& Item, FName Profile, const TArray<FString>& FilterTerms)
	{
		const int32 Original = Real_NiagaraWeight ? Real_NiagaraWeight(Item, Profile, FilterTerms) : 0;
		if (Original > 0 || !FStarryDictionary::Get().IsEnabled() || !AnyTermIsChinese(FilterTerms))
		{
			return Original;
		}
		return ChineseTermsMatch(Item, FilterTerms) ? 100 : Original;
	}

	int32 Hook_NiagaraWeightLegacy(const TSharedPtr<FNiagaraMenuAction_Generic>& Item, const TArray<FString>& FilterTerms)
	{
		const int32 Original = Real_NiagaraWeightLegacy ? Real_NiagaraWeightLegacy(Item, FilterTerms) : 0;
		if (Original > 0 || !FStarryDictionary::Get().IsEnabled() || !AnyTermIsChinese(FilterTerms))
		{
			return Original;
		}
		return ChineseTermsMatch(Item, FilterTerms) ? 100 : Original;
	}

	bool InstallNiagaraHooks()
	{
		if (bNiagaraHooksInstalled)
		{
			return true;
		}

		const bool bMatch = InstallOne(TEXT("NiagaraEditor"), Export_NiagaraMatch,
			reinterpret_cast<void*>(&Hook_NiagaraMatch), reinterpret_cast<void**>(&Real_NiagaraMatch), TEXT("Niagara DoesItemMatchFilterText"));
		bool bWeight = InstallOne(TEXT("NiagaraEditor"), Export_NiagaraWeight,
			reinterpret_cast<void*>(&Hook_NiagaraWeight), reinterpret_cast<void**>(&Real_NiagaraWeight), TEXT("Niagara GetWeightForItem"));
		if (!bWeight)
		{
			bWeight = InstallOne(TEXT("NiagaraEditor"), Export_NiagaraWeightLegacy,
				reinterpret_cast<void*>(&Hook_NiagaraWeightLegacy), reinterpret_cast<void**>(&Real_NiagaraWeightLegacy),
				TEXT("Niagara GetWeightForItem (5.4/5.5)"));
		}

		bNiagaraHooksInstalled = bMatch || bWeight;
		return bNiagaraHooksInstalled;
	}

	bool LooksHarvestable(const FString& Text)
	{
		if (Text.Len() < 2 || Text.Len() > 400)
		{
			return false;
		}
		if (Text.Contains(TEXT("\n")) || Text.Contains(TEXT("\r")) || Text.Contains(TEXT("\t")))
		{
			return false;
		}
		if (Text.Contains(TEXT("/")) || Text.Contains(TEXT("\\")) || Text.Contains(TEXT("://")))
		{
			return false;
		}
		FString Trimmed = Text;
		Trimmed.TrimStartAndEndInline();
		if (Trimmed.Len() >= 20 && Trimmed.StartsWith(TEXT("sk-"), ESearchCase::IgnoreCase))
		{
			return false;
		}
		if (Trimmed.Contains(TEXT("Bearer "), ESearchCase::IgnoreCase))
		{
			return false;
		}
		{
			bool bHasSpace = false;
			bool bHasDigit = false;
			bool bHasLetter = false;
			for (const TCHAR C : Trimmed)
			{
				bHasSpace |= FChar::IsWhitespace(C);
				bHasDigit |= FChar::IsDigit(C);
				bHasLetter |= FChar::IsAlpha(C);
			}
			if (!bHasSpace && bHasDigit && bHasLetter && Trimmed.Len() >= 20)
			{
				return false;
			}
		}
		bool bHasAlpha = false;
		for (const TCHAR C : Text)
		{
			if (C > 127 || !FChar::IsPrint(C))
			{
				return false;
			}
			bHasAlpha |= FChar::IsAlpha(C);
		}
		return bHasAlpha;
	}

	void DumpGapsImpl()
	{
		TArray<TPair<FString, FGapRecord>> Sorted;
		{
			FScopeLock Lock(&GGapLock);
			Sorted.Reserve(GGaps.Num());
			for (const TPair<FString, FGapRecord>& Pair : GGaps)
			{
				Sorted.Emplace(Pair.Key, Pair.Value);
			}
		}
		Sorted.Sort([](const TPair<FString, FGapRecord>& A, const TPair<FString, FGapRecord>& B)
		{
			return A.Value.Count > B.Value.Count;
		});

		const FString Directory = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("StarryUEZh"));
		IFileManager::Get().MakeDirectory(*Directory, true);
		const FString Path = FPaths::Combine(Directory, TEXT("gaps.tsv"));

		FString Output = TEXT("# count\tsource\twindow\n");
		for (const TPair<FString, FGapRecord>& Pair : Sorted)
		{
			Output += FString::Printf(TEXT("%d\t%s\t%s\n"), Pair.Value.Count, *Pair.Key, *Pair.Value.Window);
		}
		FFileHelper::SaveStringToFile(Output, *Path);
		UE_LOG(LogStarryUEZh, Log, TEXT("缺口清单：%d 条 -> %s"), Sorted.Num(), *Path);
	}

	// Callees hold the engine temporaries; the __try frame itself must stay free
	// of objects with destructors or MSVC raises C2712.
	void ReadExpressionCaption(UMaterialExpression* Expression, TArray<FString>& OutCaptions)
	{
		Expression->GetCaption(OutCaptions);
	}

	void ReadExpressionDescription(UMaterialExpression* Expression, FString& OutDescription)
	{
		OutDescription = Expression->GetDescription();
	}

	void ReadExpressionKeywords(UMaterialExpression* Expression, FString& OutKeywords)
	{
		OutKeywords = Expression->GetKeywords().ToString();
	}

	// UE 5.5's UMaterialExpressionObjectPositionWS::GetCaption dereferences
	// Material->MaterialDomain, and Material is null on a CDO. UMaterialExpression
	// ::GetDescription() calls the virtual GetCaption() again, so read every
	// CDO's display text under one SEH guard: a broken engine expression must
	// not take down the whole harvest (issue #1).
	bool TryGetMaterialExpressionText(UMaterialExpression* Expression, TArray<FString>& OutCaptions, FString& OutDescription, FString& OutKeywords)
	{
#if PLATFORM_WINDOWS
		__try
		{
			ReadExpressionCaption(Expression, OutCaptions);
			ReadExpressionDescription(Expression, OutDescription);
			ReadExpressionKeywords(Expression, OutKeywords);
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
#else
		ReadExpressionCaption(Expression, OutCaptions);
		ReadExpressionDescription(Expression, OutDescription);
		ReadExpressionKeywords(Expression, OutKeywords);
		return true;
#endif
	}

	// ---------------------------------------------------------------------
	// Incremental dictionary harvest.
	//
	// The harvest used to run as a single blocking call on the game thread:
	// ~20 s of frozen editor even on an empty project, far longer on large
	// projects or slow machines. It is now a small state machine driven by
	// FTSTicker: every tick does at most a few milliseconds of work and gives
	// control back to Slate, reports its stage/progress, and can be cancelled.
	// HarvestStatic() drives the same state machine to completion for
	// command-line automation.
	// ---------------------------------------------------------------------

	const double HarvestSliceSeconds = 0.006;
	const int32 HarvestMaxFilesPerRoot = 3000;
	const int32 HarvestDescriptionChunkBytes = 64 * 1024;

	enum class EHarvestStage : int32
	{
		None = 0,
		MaterialExpressions,
		MaterialFunctions,
		AnimBlueprints,
		Skeletons,
		Functions,
		Enums,
		Properties,
		Classes,
		Descriptions,
		Finalize,
		Done
	};

	struct FHarvestDescRoot
	{
		FString Root;
		FString Category;
		double Deadline = 0.0;
		bool bPluginRoot = false;
		bool bInit = false;
		bool bDone = false;
		bool bFileOpen = false;
		TArray<FString> Files;
		int32 FileIndex = 0;
		int32 ScannedFiles = 0;
		FString FileCategory;
		TArray<uint8> Data;
		int32 DataOffset = 0;
		FString Current;
	};

	struct FHarvestState
	{
		bool bRunning = false;
		bool bCancelRequested = false;
		bool bFinished = false;
		bool bLastCancelled = false;
		int32 LastUniqueCount = 0;

		TMap<FString, FString> Harvested;

		EHarvestStage Stage = EHarvestStage::None;
		int32 StageIndex = 0;
		int32 StageTotal = 0;

		TArray<TWeakObjectPtr<UClass>> ExprClasses;
		TArray<FAssetData> AssetList;
		TArray<TWeakObjectPtr<UFunction>> Functions;
		TArray<TWeakObjectPtr<UEnum>> Enums;
		TArray<TWeakObjectPtr<UClass>> Classes;
		TArray<FHarvestDescRoot> DescRoots;
		int32 DescRootIndex = 0;

		int32 MaterialCount = 0;
		int32 FunctionInputCount = 0;
		int32 AnimStateCount = 0;
		int32 BoneCount = 0;
		int32 FunctionCount = 0;
		int32 EnumCount = 0;
		int32 PropertyCount = 0;
		int32 ClassCount = 0;
		double DescStartTime = 0.0;
	};

	FHarvestState GHarvest;
	FTSTicker::FDelegateHandle GHarvestTicker;

	void HarvestAdd(const FString& Text, const TCHAR* Category)
	{
		if (LooksHarvestable(Text))
		{
			GHarvest.Harvested.FindOrAdd(Text) = Category;
		}
	}

	void HarvestConsiderDescription(const FString& Text, const FString& FileCategory)
	{
		if (Text.Len() < 15 || Text.Len() > 400 || !LooksHarvestable(Text))
		{
			return;
		}
		int32 Spaces = 0;
		int32 Letters = 0;
		for (const TCHAR C : Text)
		{
			Spaces += C == TEXT(' ') ? 1 : 0;
			Letters += FChar::IsAlpha(C) ? 1 : 0;
		}
		if (Spaces < 3 || Letters * 100 < Text.Len() * 80)
		{
			return;
		}
		if (!FChar::IsUpper(Text[0]) || Text.Contains(TEXT("Default value for")))
		{
			return;
		}
		GHarvest.Harvested.FindOrAdd(Text) = FileCategory;
	}

	// Niagara module assets store parameter names as fully qualified strings
	// ("Module.Noise Strength"). The UI shows the leaf name, so collect every
	// spaced leaf that looks like a display name.
	void HarvestConsiderParameter(const FString& Text)
	{
		static const TCHAR* Prefixes[] = {
			TEXT("Local.Module."), TEXT("Output.Module."), TEXT("Module."),
			TEXT("Particles."), TEXT("Emitter."), TEXT("System."),
			TEXT("Transient."), TEXT("Engine.")
		};
		for (const TCHAR* Prefix : Prefixes)
		{
			if (!Text.StartsWith(Prefix, ESearchCase::CaseSensitive))
			{
				continue;
			}
			const FString Leaf = Text.Mid(FCString::Strlen(Prefix));
			if (Leaf.Len() < 3 || Leaf.Len() > 80
				|| !Leaf.Contains(TEXT(" "))
				|| !FChar::IsUpper(Leaf[0])
				|| !LooksHarvestable(Leaf))
			{
				return;
			}
			GHarvest.Harvested.FindOrAdd(Leaf) = TEXT("NiagaraParameter");
			return;
		}
	}

	void HarvestClearWork()
	{
		GHarvest.Harvested.Reset();
		GHarvest.ExprClasses.Reset();
		GHarvest.AssetList.Reset();
		GHarvest.Functions.Reset();
		GHarvest.Enums.Reset();
		GHarvest.Classes.Reset();
		GHarvest.DescRoots.Reset();
		GHarvest.DescRootIndex = 0;
		GHarvest.Stage = EHarvestStage::None;
		GHarvest.StageIndex = 0;
		GHarvest.StageTotal = 0;
		GHarvest.MaterialCount = 0;
		GHarvest.FunctionInputCount = 0;
		GHarvest.AnimStateCount = 0;
		GHarvest.BoneCount = 0;
		GHarvest.FunctionCount = 0;
		GHarvest.EnumCount = 0;
		GHarvest.PropertyCount = 0;
		GHarvest.ClassCount = 0;
		GHarvest.DescStartTime = 0.0;
	}

	void HarvestFinishJob(bool bCancelled)
	{
		if (bCancelled)
		{
			UE_LOG(LogStarryUEZh, Log, TEXT("扫描词条已取消"));
			GHarvest.LastUniqueCount = 0;
		}
		HarvestClearWork();
		GHarvest.bRunning = false;
		GHarvest.bFinished = true;
		GHarvest.bLastCancelled = bCancelled;
		GHarvest.bCancelRequested = false;
	}

	const TCHAR* HarvestStageLabel(EHarvestStage Stage)
	{
		switch (Stage)
		{
		case EHarvestStage::MaterialExpressions: return TEXT("材质表达式");
		case EHarvestStage::MaterialFunctions: return TEXT("材质函数引脚");
		case EHarvestStage::AnimBlueprints: return TEXT("动画蓝图状态");
		case EHarvestStage::Skeletons: return TEXT("骨骼");
		case EHarvestStage::Functions: return TEXT("函数");
		case EHarvestStage::Enums: return TEXT("枚举");
		case EHarvestStage::Properties: return TEXT("属性");
		case EHarvestStage::Classes: return TEXT("类名");
		case EHarvestStage::Descriptions: return TEXT("说明文字");
		case EHarvestStage::Finalize: return TEXT("写出结果");
		default: return TEXT("");
		}
	}

	void HarvestEnterStage(EHarvestStage NewStage)
	{
		GHarvest.Stage = NewStage;
		GHarvest.StageIndex = 0;
		GHarvest.StageTotal = 0;

		switch (NewStage)
		{
		case EHarvestStage::MaterialExpressions:
			for (TObjectIterator<UClass> It; It; ++It)
			{
				UClass* Class = *It;
				if (!Class->IsChildOf(UMaterialExpression::StaticClass())
					|| Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists))
				{
					continue;
				}
				GHarvest.ExprClasses.Add(Class);
			}
			GHarvest.StageTotal = GHarvest.ExprClasses.Num();
			break;

		case EHarvestStage::MaterialFunctions:
		{
			GHarvest.AssetList.Reset();
			FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
			IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();
			AssetRegistry.GetAssetsByClass(MakeAssetClassQuery(UMaterialFunction::StaticClass()), GHarvest.AssetList, true);
			GHarvest.StageTotal = GHarvest.AssetList.Num();
			break;
		}

		case EHarvestStage::AnimBlueprints:
		{
			GHarvest.AssetList.Reset();
			FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
			IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();
			AssetRegistry.GetAssetsByClass(MakeAssetClassQuery(UAnimBlueprint::StaticClass()), GHarvest.AssetList, true);
			GHarvest.StageTotal = GHarvest.AssetList.Num();
			break;
		}

		case EHarvestStage::Skeletons:
		{
			GHarvest.AssetList.Reset();
			FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
			IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();
			AssetRegistry.GetAssetsByClass(MakeAssetClassQuery(USkeleton::StaticClass()), GHarvest.AssetList, true);
			GHarvest.StageTotal = GHarvest.AssetList.Num();
			break;
		}

		case EHarvestStage::Functions:
			for (TObjectIterator<UFunction> It; It; ++It)
			{
				GHarvest.Functions.Add(*It);
			}
			GHarvest.StageTotal = GHarvest.Functions.Num();
			break;

		case EHarvestStage::Enums:
			for (TObjectIterator<UEnum> It; It; ++It)
			{
				GHarvest.Enums.Add(*It);
			}
			GHarvest.StageTotal = GHarvest.Enums.Num();
			break;

		case EHarvestStage::Properties:
		case EHarvestStage::Classes:
			GHarvest.Classes.Reset();
			for (TObjectIterator<UClass> It; It; ++It)
			{
				GHarvest.Classes.Add(*It);
			}
			GHarvest.StageTotal = GHarvest.Classes.Num();
			break;

		case EHarvestStage::Descriptions:
		{
			GHarvest.DescStartTime = FPlatformTime::Seconds();
			GHarvest.DescRoots.Reset();
			GHarvest.DescRootIndex = 0;

			auto AddRoot = [](const FString& Root, const FString& Category, double Deadline, bool bPluginRoot)
			{
				if (Root.IsEmpty() || !IFileManager::Get().DirectoryExists(*Root))
				{
					return;
				}
				FHarvestDescRoot NewRoot;
				NewRoot.Root = Root;
				NewRoot.Category = Category;
				NewRoot.Deadline = Deadline;
				NewRoot.bPluginRoot = bPluginRoot;
				GHarvest.DescRoots.Add(MoveTemp(NewRoot));
			};

			AddRoot(FPaths::Combine(FPaths::EnginePluginsDir(), TEXT("FX/Niagara/Content")),
				TEXT("NiagaraDescription"), GHarvest.DescStartTime + 8.0, false);
			AddRoot(FPaths::Combine(FPaths::EngineContentDir(), TEXT("Functions")),
				TEXT("MaterialDescription"), GHarvest.DescStartTime + 12.0, false);
			AddRoot(FPaths::EngineContentDir(), TEXT("EngineDescription"), GHarvest.DescStartTime + 16.0, false);
			AddRoot(FPaths::ProjectContentDir(), TEXT("ProjectDescription"), GHarvest.DescStartTime + 24.0, false);
			AddRoot(FPaths::ProjectPluginsDir(), TEXT("ProjectPluginDescription"), GHarvest.DescStartTime + 28.0, false);

			// Enabled plugins can add their own editor UI and descriptions.
			const double PluginDeadline = GHarvest.DescStartTime + 40.0;
			IPluginManager& PluginManager = IPluginManager::Get();
			for (const TSharedRef<IPlugin>& Plugin : PluginManager.GetEnabledPlugins())
			{
				const FString ContentDir = Plugin->GetContentDir();
				if (ContentDir.IsEmpty() || Plugin->GetName() == TEXT("StarryUEZh"))
				{
					continue;
				}
				const FString Category = FString::Printf(TEXT("PluginDescription:%s"), *Plugin->GetName());
				AddRoot(ContentDir, Category, PluginDeadline, true);
			}
			GHarvest.StageTotal = GHarvest.DescRoots.Num();
			break;
		}

		default:
			break;
		}
	}

	void HarvestLeaveStage(EHarvestStage FinishedStage)
	{
		switch (FinishedStage)
		{
		case EHarvestStage::MaterialFunctions:
			UE_LOG(LogStarryUEZh, Log, TEXT("材质函数引脚扫描：%d 个资产，%d 个输入/输出"), GHarvest.AssetList.Num(), GHarvest.FunctionInputCount);
			break;
		case EHarvestStage::AnimBlueprints:
			UE_LOG(LogStarryUEZh, Log, TEXT("动画蓝图状态扫描：%d 个蓝图，%d 个状态/过渡"), GHarvest.AssetList.Num(), GHarvest.AnimStateCount);
			break;
		case EHarvestStage::Skeletons:
			UE_LOG(LogStarryUEZh, Log, TEXT("骨骼扫描：%d 个骨架，%d 个骨骼"), GHarvest.AssetList.Num(), GHarvest.BoneCount);
			break;
		default:
			break;
		}
	}

	// Returns true when the current item stage is finished, false when the
	// frame budget ran out and the stage needs another tick.
	bool HarvestRunStage(double FrameDeadline)
	{
		switch (GHarvest.Stage)
		{
		case EHarvestStage::MaterialExpressions:
			while (GHarvest.StageIndex < GHarvest.StageTotal)
			{
				if (FPlatformTime::Seconds() >= FrameDeadline)
				{
					return false;
				}
				UClass* Class = GHarvest.ExprClasses[GHarvest.StageIndex++].Get();
				if (!Class)
				{
					continue;
				}
				if (UMaterialExpression* CDO = Cast<UMaterialExpression>(Class->GetDefaultObject()))
				{
					TArray<FString> Captions;
					FString Description;
					FString Keywords;
					if (TryGetMaterialExpressionText(CDO, Captions, Description, Keywords))
					{
						for (const FString& Caption : Captions)
						{
							HarvestAdd(Caption, TEXT("MaterialExpression"));
						}
						HarvestAdd(Description, TEXT("MaterialExpression"));
						HarvestAdd(Keywords, TEXT("MaterialKeywords"));
					}
					else
					{
						UE_LOG(LogStarryUEZh, Warning, TEXT("扫描词条：跳过读取崩溃的表达式 %s"), *Class->GetName());
					}
					++GHarvest.MaterialCount;
				}
			}
			return true;

		case EHarvestStage::MaterialFunctions:
			while (GHarvest.StageIndex < GHarvest.StageTotal)
			{
				if (FPlatformTime::Seconds() >= FrameDeadline)
				{
					return false;
				}
				const FAssetData Asset = GHarvest.AssetList[GHarvest.StageIndex++];
				UMaterialFunction* Function = Cast<UMaterialFunction>(Asset.GetAsset());
				if (!Function)
				{
					continue;
				}
				TArray<FFunctionExpressionInput> Inputs;
				TArray<FFunctionExpressionOutput> Outputs;
				Function->GetInputsAndOutputs(Inputs, Outputs);
				for (const FFunctionExpressionInput& Input : Inputs)
				{
					if (Input.ExpressionInput)
					{
						HarvestAdd(Input.ExpressionInput->InputName.ToString(), TEXT("MaterialFunctionInput"));
						HarvestAdd(Input.ExpressionInput->Description, TEXT("MaterialFunctionInputTooltip"));
						++GHarvest.FunctionInputCount;
					}
				}
				for (const FFunctionExpressionOutput& Output : Outputs)
				{
					if (Output.ExpressionOutput)
					{
						HarvestAdd(Output.ExpressionOutput->OutputName.ToString(), TEXT("MaterialFunctionOutput"));
						++GHarvest.FunctionInputCount;
					}
				}
			}
			return true;

		case EHarvestStage::AnimBlueprints:
			while (GHarvest.StageIndex < GHarvest.StageTotal)
			{
				if (FPlatformTime::Seconds() >= FrameDeadline)
				{
					return false;
				}
				const FAssetData Asset = GHarvest.AssetList[GHarvest.StageIndex++];
				UAnimBlueprint* Blueprint = Cast<UAnimBlueprint>(Asset.GetAsset());
				if (!Blueprint)
				{
					continue;
				}
				ForEachObjectWithPackage(Blueprint->GetPackage(), [](UObject* Object)
				{
					UAnimationStateMachineGraph* Graph = Cast<UAnimationStateMachineGraph>(Object);
					if (!Graph)
					{
						return true;
					}
					for (UEdGraphNode* Node : Graph->Nodes)
					{
						if (const UAnimStateNodeBase* StateNode = Cast<UAnimStateNodeBase>(Node))
						{
							HarvestAdd(StateNode->GetNodeTitle(ENodeTitleType::FullTitle).ToString(), TEXT("AnimState"));
							++GHarvest.AnimStateCount;
						}
					}
					return true;
				}, true, RF_NoFlags, EInternalObjectFlags::None);
			}
			return true;

		case EHarvestStage::Skeletons:
			while (GHarvest.StageIndex < GHarvest.StageTotal)
			{
				if (FPlatformTime::Seconds() >= FrameDeadline)
				{
					return false;
				}
				const FAssetData Asset = GHarvest.AssetList[GHarvest.StageIndex++];
				USkeleton* Skeleton = Cast<USkeleton>(Asset.GetAsset());
				if (!Skeleton)
				{
					continue;
				}
				const FReferenceSkeleton& ReferenceSkeleton = Skeleton->GetReferenceSkeleton();
				for (int32 BoneIndex = 0; BoneIndex < ReferenceSkeleton.GetNum(); ++BoneIndex)
				{
					HarvestAdd(ReferenceSkeleton.GetBoneName(BoneIndex).ToString(), TEXT("BoneName"));
					++GHarvest.BoneCount;
				}
			}
			return true;

		case EHarvestStage::Functions:
			while (GHarvest.StageIndex < GHarvest.StageTotal)
			{
				if (FPlatformTime::Seconds() >= FrameDeadline)
				{
					return false;
				}
				UFunction* Function = GHarvest.Functions[GHarvest.StageIndex++].Get();
				if (!Function)
				{
					continue;
				}
				const FString OwnerName = Function->GetOuter() ? Function->GetOuter()->GetName() : FString();
#if ENGINE_MAJOR_VERSION > 5 || ENGINE_MINOR_VERSION >= 5
				HarvestAdd(ObjectTools::GetUserFacingFunctionName(Function, true).ToString(), TEXT("UFunction"));
#else
				HarvestAdd(UK2Node_CallFunction::GetUserFacingFunctionName(Function).ToString(), TEXT("UFunction"));
#endif
				HarvestAdd(Function->GetDisplayNameText().ToString(), *FString::Printf(TEXT("UFunctionDisplayName:%s"), *OwnerName));
				HarvestAdd(Function->GetToolTipText().ToString(), *FString::Printf(TEXT("UFunctionTooltip:%s"), *OwnerName));
				++GHarvest.FunctionCount;
			}
			return true;

		case EHarvestStage::Enums:
			while (GHarvest.StageIndex < GHarvest.StageTotal)
			{
				if (FPlatformTime::Seconds() >= FrameDeadline)
				{
					return false;
				}
				UEnum* Enum = GHarvest.Enums[GHarvest.StageIndex++].Get();
				if (!Enum)
				{
					continue;
				}
				const FString EnumName = Enum->GetName();
				for (int32 Index = 0; Index < Enum->NumEnums(); ++Index)
				{
					HarvestAdd(Enum->GetDisplayNameTextByIndex(Index).ToString(),
						*FString::Printf(TEXT("UEnum:%s"), *EnumName));
				}
				++GHarvest.EnumCount;
			}
			return true;

		case EHarvestStage::Properties:
			while (GHarvest.StageIndex < GHarvest.StageTotal)
			{
				if (FPlatformTime::Seconds() >= FrameDeadline)
				{
					return false;
				}
				UClass* Class = GHarvest.Classes[GHarvest.StageIndex++].Get();
				if (!Class)
				{
					continue;
				}
				const FString ClassName = Class->GetName();
				for (TFieldIterator<FProperty> PropIt(Class); PropIt; ++PropIt)
				{
					HarvestAdd(PropIt->GetDisplayNameText().ToString(),
						*FString::Printf(TEXT("Property:%s"), *ClassName));
					HarvestAdd(PropIt->GetToolTipText().ToString(),
						*FString::Printf(TEXT("PropertyTooltip:%s"), *ClassName));
					++GHarvest.PropertyCount;
				}
			}
			return true;

		case EHarvestStage::Classes:
			while (GHarvest.StageIndex < GHarvest.StageTotal)
			{
				if (FPlatformTime::Seconds() >= FrameDeadline)
				{
					return false;
				}
				UClass* Class = GHarvest.Classes[GHarvest.StageIndex++].Get();
				if (!Class || Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists))
				{
					continue;
				}
				HarvestAdd(Class->GetDisplayNameText().ToString(),
					*FString::Printf(TEXT("UClass:%s"), *Class->GetName()));
				++GHarvest.ClassCount;
			}
			return true;

		default:
			return true;
		}
	}

	// Returns true when this root is finished, false when the budget ran out.
	bool HarvestRunDescriptionRoot(FHarvestDescRoot& Root, double FrameDeadline)
	{
		while (true)
		{
			if (Root.bDone)
			{
				return true;
			}
			if (!Root.bFileOpen)
			{
				if (Root.FileIndex >= Root.Files.Num())
				{
					Root.bDone = true;
					return true;
				}
				if (FPlatformTime::Seconds() >= FrameDeadline)
				{
					return false;
				}
				if (++Root.ScannedFiles > HarvestMaxFilesPerRoot)
				{
					UE_LOG(LogStarryUEZh, Warning, TEXT("描述扫描达到上限（%d 个文件），其余跳过：%s"), HarvestMaxFilesPerRoot, *Root.Root);
					Root.bDone = true;
					return true;
				}
				if (FPlatformTime::Seconds() > Root.Deadline)
				{
					UE_LOG(LogStarryUEZh, Log, TEXT("描述扫描超时，跳过剩余文件：%s"), *Root.Root);
					Root.bDone = true;
					return true;
				}
				const FString File = Root.Files[Root.FileIndex++];
				if (File.Contains(TEXT("/Intermediate/")) || File.Contains(TEXT("/Saved/")))
				{
					continue;
				}
				if (IFileManager::Get().FileSize(*File) > 8 * 1024 * 1024)
				{
					continue;
				}
				Root.Data.Reset();
				if (!FFileHelper::LoadFileToArray(Root.Data, *File))
				{
					continue;
				}
				Root.FileCategory = FString::Printf(TEXT("%s:%s"), *Root.Category, *FPaths::GetBaseFilename(File));
				Root.DataOffset = 0;
				Root.Current.Reset();
				Root.Current.Reserve(256);
				Root.bFileOpen = true;
			}

			// Read at most one chunk per slice so even an 8 MB asset cannot
			// hold the frame for long.
			const int32 Total = Root.Data.Num();
			const int32 End = FMath::Min(Total, Root.DataOffset + HarvestDescriptionChunkBytes);
			for (; Root.DataOffset < End; ++Root.DataOffset)
			{
				const uint8 Byte = Root.Data[Root.DataOffset];
				if (Byte >= 32 && Byte < 127)
				{
					Root.Current.AppendChar(static_cast<TCHAR>(Byte));
				}
				else if (!Root.Current.IsEmpty())
				{
					HarvestConsiderDescription(Root.Current, Root.FileCategory);
					HarvestConsiderParameter(Root.Current);
					Root.Current.Reset();
				}
			}
			if (Root.DataOffset >= Total)
			{
				if (!Root.Current.IsEmpty())
				{
					HarvestConsiderDescription(Root.Current, Root.FileCategory);
					HarvestConsiderParameter(Root.Current);
					Root.Current.Reset();
				}
				Root.Data.Reset();
				Root.bFileOpen = false;
			}
			else if (FPlatformTime::Seconds() >= FrameDeadline)
			{
				return false;
			}
		}
	}

	bool HarvestRunDescriptions(double FrameDeadline)
	{
		while (GHarvest.DescRootIndex < GHarvest.DescRoots.Num())
		{
			if (FPlatformTime::Seconds() >= FrameDeadline)
			{
				GHarvest.StageIndex = GHarvest.DescRootIndex;
				return false;
			}
			FHarvestDescRoot& Root = GHarvest.DescRoots[GHarvest.DescRootIndex];
			if (!Root.bInit)
			{
				Root.bInit = true;
				if (Root.bPluginRoot && FPlatformTime::Seconds() > Root.Deadline)
				{
					UE_LOG(LogStarryUEZh, Log, TEXT("插件描述扫描超时，跳过其余插件"));
					for (int32 Index = GHarvest.DescRootIndex; Index < GHarvest.DescRoots.Num(); ++Index)
					{
						if (GHarvest.DescRoots[Index].bPluginRoot)
						{
							GHarvest.DescRoots[Index].bInit = true;
							GHarvest.DescRoots[Index].bDone = true;
						}
					}
				}
				else if (IFileManager::Get().DirectoryExists(*Root.Root))
				{
					IFileManager::Get().FindFilesRecursive(Root.Files, *Root.Root, TEXT("*.uasset"), true, false);
				}
			}
			if (!Root.bDone)
			{
				if (!HarvestRunDescriptionRoot(Root, FrameDeadline))
				{
					GHarvest.StageIndex = GHarvest.DescRootIndex;
					return false;
				}
			}
			++GHarvest.DescRootIndex;
			GHarvest.StageIndex = GHarvest.DescRootIndex;
		}
		return true;
	}

	void HarvestFinalize()
	{
		TArray<TPair<FString, FString>> Sorted;
		Sorted.Reserve(GHarvest.Harvested.Num());
		for (const TPair<FString, FString>& Pair : GHarvest.Harvested)
		{
			Sorted.Emplace(Pair.Key, Pair.Value);
		}
		Sorted.Sort([](const TPair<FString, FString>& A, const TPair<FString, FString>& B)
		{
			return A.Value < B.Value || (A.Value == B.Value && A.Key < B.Key);
		});

		const FString Directory = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("StarryUEZh"));
		IFileManager::Get().MakeDirectory(*Directory, true);
		const FString Path = FPaths::Combine(Directory, TEXT("harvest.tsv"));

		FString Output = TEXT("# category\tsource\n");
		Output.Reserve(Sorted.Num() * 48);
		for (const TPair<FString, FString>& Pair : Sorted)
		{
			Output += FString::Printf(TEXT("%s\t%s\n"), *Pair.Value, *Pair.Key);
		}
		FFileHelper::SaveStringToFile(Output, *Path);
		GHarvest.LastUniqueCount = Sorted.Num();
		UE_LOG(LogStarryUEZh, Log, TEXT("静态采词：材质 %d，函数 %d，枚举 %d，属性 %d，唯一 %d 条 -> %s"),
			GHarvest.MaterialCount, GHarvest.FunctionCount, GHarvest.EnumCount, GHarvest.PropertyCount, Sorted.Num(), *Path);
	}

	// Runs the job for at most the given wall-clock budget. Returns true while
	// the job is still running, false once it finished or was cancelled.
	bool HarvestAdvance(double FrameBudget)
	{
		if (!GHarvest.bRunning)
		{
			return false;
		}
		const double Deadline = FPlatformTime::Seconds() + FMath::Max(0.0001, FrameBudget);
		while (GHarvest.bRunning)
		{
			if (GHarvest.bCancelRequested)
			{
				HarvestFinishJob(true);
				return false;
			}
			if (GHarvest.Stage == EHarvestStage::None)
			{
				HarvestEnterStage(EHarvestStage::MaterialExpressions);
				continue;
			}

			bool bStageDone = false;
			if (GHarvest.Stage == EHarvestStage::Finalize)
			{
				HarvestFinalize();
				bStageDone = true;
			}
			else if (GHarvest.Stage == EHarvestStage::Descriptions)
			{
				bStageDone = HarvestRunDescriptions(Deadline);
			}
			else if (GHarvest.Stage == EHarvestStage::Done)
			{
				HarvestFinishJob(false);
				return false;
			}
			else
			{
				bStageDone = HarvestRunStage(Deadline);
			}

			if (!bStageDone)
			{
				return true;
			}

			HarvestLeaveStage(GHarvest.Stage);
			if (GHarvest.Stage == EHarvestStage::Finalize)
			{
				HarvestFinishJob(false);
				return false;
			}
			HarvestEnterStage(static_cast<EHarvestStage>(static_cast<int32>(GHarvest.Stage) + 1));
			if (FPlatformTime::Seconds() >= Deadline)
			{
				return true;
			}
		}
		return false;
	}

	bool HarvestTick(float DeltaTime)
	{
		if (!HarvestAdvance(HarvestSliceSeconds))
		{
			GHarvestTicker.Reset();
			return false;
		}
		return true;
	}
}

namespace StarryHooks
{
	bool Install()
	{
		bool bAny = false;

		bAny |= InstallOne(TEXT("Slate"), Export_SetText,
			reinterpret_cast<void*>(&Hook_SetText), reinterpret_cast<void**>(&Real_SetText), TEXT("FPlainTextLayoutMarshaller::SetText"));
		bAny |= InstallOne(TEXT("Slate"), Export_RichSetText,
			reinterpret_cast<void*>(&Hook_RichSetText), reinterpret_cast<void**>(&Real_RichSetText), TEXT("FRichTextLayoutMarshaller::SetText"));
		bAny |= InstallOne(TEXT("Slate"), Export_ComputeDesiredSize,
			reinterpret_cast<void*>(&Hook_ComputeDesiredSize), reinterpret_cast<void**>(&Real_ComputeDesiredSize), TEXT("FSlateTextBlockLayout::ComputeDesiredSize"));
		bAny |= InstallOne(TEXT("SlateCore"), Export_MeasureText,
			reinterpret_cast<void*>(&Hook_MeasureText), reinterpret_cast<void**>(&Real_MeasureText), TEXT("FSlateFontMeasure::Measure(FText)"));
		bAny |= InstallOne(TEXT("SlateCore"), Export_MakeText,
			reinterpret_cast<void*>(&Hook_MakeText), reinterpret_cast<void**>(&Real_MakeText), TEXT("FSlateDrawElement::MakeText"));
		bAny |= InstallOne(TEXT("Engine"), Export_UpdateSearchData,
			reinterpret_cast<void*>(&Hook_UpdateSearchData), reinterpret_cast<void**>(&Real_UpdateSearchData), TEXT("FEdGraphSchemaAction::UpdateSearchData"));

		LogSetTextVTable();

		InstallNiagaraHooks();

		return bAny;
	}

	void Uninstall()
	{
		if (GHarvestTicker.IsValid())
		{
			FTSTicker::GetCoreTicker().RemoveTicker(GHarvestTicker);
			GHarvestTicker.Reset();
		}
		if (GHarvest.bRunning)
		{
			HarvestFinishJob(true);
		}
		if (InstalledHooks.Num() > 0)
		{
			DetourTransactionBegin();
			DetourUpdateThread(GetCurrentThread());
			for (const FHookRecord& Record : InstalledHooks)
			{
				DetourDetach(reinterpret_cast<PVOID*>(Record.RealSlot), Record.Hook);
			}
			DetourTransactionCommit();
			InstalledHooks.Reset();
		}

		Real_SetText = nullptr;
		Real_RichSetText = nullptr;
		Real_ComputeDesiredSize = nullptr;
		Real_MeasureText = nullptr;
		Real_MakeText = nullptr;
		Real_UpdateSearchData = nullptr;
		Real_NiagaraMatch = nullptr;
		Real_NiagaraWeight = nullptr;
		Real_NiagaraWeightLegacy = nullptr;
		bNiagaraHooksInstalled = false;
	}

	void RequestRefresh()
	{
		if (!FSlateApplication::IsInitialized())
		{
			return;
		}

		static int32 GRefreshTicks = 0;
		bRefreshPending.store(true, std::memory_order_relaxed);
		GRefreshTicks = 10;
		FSlateApplicationBase::Get().InvalidateAllWidgets(true);

		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float)
		{
			if (FSlateApplication::IsInitialized())
			{
				FSlateApplicationBase::Get().InvalidateAllWidgets(true);
			}
			if (--GRefreshTicks <= 0)
			{
				bRefreshPending.store(false, std::memory_order_relaxed);
				if (FSlateApplication::IsInitialized())
				{
					FSlateApplicationBase::Get().InvalidateAllWidgets(true);
				}
				return false;
			}
			return true;
		}), 0.2f);
	}

	bool HasNiagaraHooks()
	{
		return bNiagaraHooksInstalled;
	}

	void GetSetTextStats(int64& OutCalls, int64& OutHits)
	{
		OutCalls = GSetTextCalls;
		OutHits = GSetTextHits;
	}

	void DumpGaps()
	{
		DumpGapsImpl();
	}

	void HarvestStatic()
	{
		// Blocking variant for command-line automation: drive the same state
		// machine to completion on the calling (game) thread.
		if (GHarvest.bRunning)
		{
			return;
		}
		HarvestClearWork();
		GHarvest.bFinished = false;
		GHarvest.bLastCancelled = false;
		GHarvest.bCancelRequested = false;
		GHarvest.LastUniqueCount = 0;
		GHarvest.bRunning = true;
		HarvestEnterStage(EHarvestStage::MaterialExpressions);
		while (HarvestAdvance(0.05))
		{
		}
	}

	bool StartHarvest()
	{
		if (GHarvest.bRunning)
		{
			return false;
		}
		HarvestClearWork();
		GHarvest.bFinished = false;
		GHarvest.bLastCancelled = false;
		GHarvest.bCancelRequested = false;
		GHarvest.LastUniqueCount = 0;
		GHarvest.bRunning = true;
		HarvestEnterStage(EHarvestStage::MaterialExpressions);
		if (!GHarvestTicker.IsValid())
		{
			GHarvestTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateStatic(&HarvestTick), 0.0f);
		}
		UE_LOG(LogStarryUEZh, Log, TEXT("扫描词条：开始（分帧执行，可取消）"));
		return true;
	}

	void CancelHarvest()
	{
		if (GHarvest.bRunning)
		{
			GHarvest.bCancelRequested = true;
		}
	}

	bool IsHarvesting()
	{
		return GHarvest.bRunning;
	}

	bool WasLastHarvestCancelled()
	{
		return GHarvest.bFinished && GHarvest.bLastCancelled;
	}

	int32 GetLastHarvestCount()
	{
		return GHarvest.LastUniqueCount;
	}

	float GetHarvestProgress()
	{
		if (GHarvest.bRunning)
		{
			// Working stages are MaterialExpressions (1) .. Finalize (10).
			const int32 StageNo = FMath::Clamp(static_cast<int32>(GHarvest.Stage) - 1, 0, 9);
			float Fraction = 0.0f;
			if (GHarvest.StageTotal > 0)
			{
				Fraction = FMath::Clamp(static_cast<float>(GHarvest.StageIndex) / static_cast<float>(GHarvest.StageTotal), 0.0f, 1.0f);
			}
			return FMath::Clamp((static_cast<float>(StageNo) + Fraction) / 10.0f, 0.0f, 0.99f);
		}
		return (GHarvest.bFinished && !GHarvest.bLastCancelled) ? 1.0f : 0.0f;
	}

	FString GetHarvestStatusText()
	{
		if (GHarvest.bRunning)
		{
			const TCHAR* Label = HarvestStageLabel(GHarvest.Stage);
			if (GHarvest.StageTotal > 0)
			{
				return FString::Printf(TEXT("正在扫描词条：%s（%d / %d）"), Label, GHarvest.StageIndex, GHarvest.StageTotal);
			}
			return FString::Printf(TEXT("正在扫描词条：%s"), Label);
		}
		return FString();
	}
}
