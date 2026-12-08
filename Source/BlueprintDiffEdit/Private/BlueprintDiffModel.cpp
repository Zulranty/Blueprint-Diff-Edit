#include "BlueprintDiffModel.h"

#include "Blueprint/WidgetTree.h"
#include "Components/NamedSlotInterface.h"
#include "Components/PanelSlot.h"
#include "Components/PanelWidget.h"
#include "DiffResults.h"
#include "DiffUtils.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "GraphDiffControl.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_MathExpression.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

#include "WidgetBlueprint.h"

#define LOCTEXT_NAMESPACE "BlueprintDiffModel"

namespace
{
	TArray<UEdGraph *> GetComparedGraphs(const UBlueprint * aBlueprint)
	{
		TArray<UEdGraph *> lGraphs;
		aBlueprint->GetAllGraphs(lGraphs);
		lGraphs.RemoveAll([aBlueprint](const UEdGraph * aGraph)
		{
			if (aGraph->GetOuter() != aBlueprint || aBlueprint->DelegateSignatureGraphs.Contains(aGraph))
				return true;

			const UEdGraphSchema_K2 * const lSchema = Cast<UEdGraphSchema_K2>(aGraph->GetSchema());
			if (!lSchema)
				return true;

			const EGraphType lType = lSchema->GetGraphType(aGraph);
			return lType != GT_Function && lType != GT_Ubergraph && lType != GT_Macro;
		});
		return lGraphs;
	}

	TMap<FGuid, UEdGraph *> IndexUniqueGraphGuids(const TArray<UEdGraph *> & aGraphs)
	{
		TMap<FGuid, UEdGraph *> lByGuid;
		for (UEdGraph * const lGraph : aGraphs)
		{
			if (!lGraph->GraphGuid.IsValid())
				continue;
			if (UEdGraph ** const lExisting = lByGuid.Find(lGraph->GraphGuid))
				*lExisting = nullptr;
			else
				lByGuid.Add(lGraph->GraphGuid, lGraph);
		}
		return lByGuid;
	}

	TArray<FBlueprintGraphPair> PairGraphs(const TArray<UEdGraph *> & aRevision, const TArray<UEdGraph *> & aWorking,
		const UObject * aRevisionRoot, const UObject * aWorkingRoot)
	{
		const auto lRevisionByGuid = IndexUniqueGraphGuids(aRevision);
		const auto lWorkingByGuid = IndexUniqueGraphGuids(aWorking);
		TMap<FString, UEdGraph *> lWorkingByPath;
		for (UEdGraph * const lGraph : aWorking)
			lWorkingByPath.Add(lGraph->GetPathName(aWorkingRoot), lGraph);

		TArray<FBlueprintGraphPair> lPairs;
		TSet<UEdGraph *> lMatched;
		for (UEdGraph * const lGraph : aRevision)
		{
			UEdGraph * const lMatch = lWorkingByGuid.FindRef(lGraph->GraphGuid);
			if (lMatch && lRevisionByGuid.FindRef(lGraph->GraphGuid) == lGraph && lMatch->Schema == lGraph->Schema)
			{
				lPairs.Add({ lGraph, lMatch });
				lMatched.Add(lMatch);
			}
			else
				lPairs.Add({ lGraph, nullptr });
		}
		for (FBlueprintGraphPair & lPair : lPairs)
		{
			if (lPair.Working.IsValid())
				continue;

			const UEdGraph * const lGraph = lPair.Revision.Get();
			UEdGraph * const lMatch = lWorkingByPath.FindRef(lGraph->GetPathName(aRevisionRoot));
			if (lMatch && lMatch->Schema == lGraph->Schema && !lMatched.Contains(lMatch))
			{
				lPair.Working = lMatch;
				lMatched.Add(lMatch);
			}
		}
		for (UEdGraph * const lGraph : aWorking)
		{
			if (!lMatched.Contains(lGraph))
				lPairs.Add({ nullptr, lGraph });
		}
		return lPairs;
	}

	bool HasGraphChanges(const FBlueprintGraphPair & aPair, FBlueprintGraphDiffs * aCachedDiffs)
	{
		UEdGraph * const lRevision = aPair.Revision.Get();
		UEdGraph * const lWorking = aPair.Working.Get();
		if (!lRevision || !lWorking || lRevision->GetFName() != lWorking->GetFName())
			return true;

		FBlueprintGraphDiffs lDiffs;
		return !BlueprintDiffModel::GetGraphDifferences(aPair, aCachedDiffs ? *aCachedDiffs : lDiffs).IsEmpty();
	}

	UK2Node_FunctionEntry * FindFunctionEntry(const UEdGraph * aGraph)
	{
		if (aGraph)
		{
			for (UEdGraphNode * const lNode : aGraph->Nodes)
			{
				if (UK2Node_FunctionEntry * const lEntry = Cast<UK2Node_FunctionEntry>(lNode))
					return lEntry;
			}
		}
		return nullptr;
	}

	FText DescribeAccess(uint32 aFlags)
	{
		switch (aFlags)
		{
		case FUNC_Public: return LOCTEXT("PublicAccess", "Public");
		case FUNC_Protected: return LOCTEXT("ProtectedAccess", "Protected");
		case FUNC_Private: return LOCTEXT("PrivateAccess", "Private");
		case 0: return LOCTEXT("DefaultAccess", "Default");
		default: return FText::FromString(FString::Printf(TEXT("0x%08X"), aFlags));
		}
	}

	using FAddFunctionFlag = TFunctionRef<void(const FText &, const FText &, const FText &, uint32)>;
	using FAddFunctionMetadata = TFunctionRef<void(const FText &, const FText &, const FText &, FName, bool)>;
	using FAddFunctionParameterChange = TFunctionRef<void(const FText &, const FText &, const FText &, EDiffType::Category, FName)>;

	FText DescribeToggle(bool aEnabled)
	{
		return aEnabled ? LOCTEXT("FlagEnabled", "On") : LOCTEXT("FlagDisabled", "Off");
	}

	void AddFunctionFlagChanges(uint32 aBefore, uint32 aAfter, FAddFunctionFlag aAdd)
	{
		uint32 lChanged = aBefore ^ aAfter;
		if (lChanged & FUNC_AccessSpecifiers)
		{
			aAdd(LOCTEXT("FunctionAccessSpecifier", "Access specifier"), DescribeAccess(aBefore & FUNC_AccessSpecifiers),
				DescribeAccess(aAfter & FUNC_AccessSpecifiers), FUNC_AccessSpecifiers);
			lChanged &= ~FUNC_AccessSpecifiers;
		}
		if (!lChanged)
			return;

		static const TPair<uint32, FText> FLAGS[] = {
			{ FUNC_Final, LOCTEXT("FinalFlag", "Final") },
			{ FUNC_RequiredAPI, LOCTEXT("RequiredApiFlag", "Required API") },
			{ FUNC_BlueprintAuthorityOnly, LOCTEXT("AuthorityFlag", "Blueprint Authority Only") },
			{ FUNC_BlueprintCosmetic, LOCTEXT("CosmeticFlag", "Blueprint Cosmetic") },
			{ FUNC_Net, LOCTEXT("ReplicatedFlag", "Replicated") },
			{ FUNC_NetReliable, LOCTEXT("ReliableFlag", "Reliable") },
			{ FUNC_NetRequest, LOCTEXT("NetRequestFlag", "Network Request") },
			{ FUNC_Exec, LOCTEXT("ExecFlag", "Exec") },
			{ FUNC_Native, LOCTEXT("NativeFlag", "Native") },
			{ FUNC_Event, LOCTEXT("EventFlag", "Event") },
			{ FUNC_NetResponse, LOCTEXT("NetResponseFlag", "Network Response") },
			{ FUNC_Static, LOCTEXT("StaticFlag", "Static") },
			{ FUNC_NetMulticast, LOCTEXT("MulticastFlag", "Multicast") },
			{ FUNC_UbergraphFunction, LOCTEXT("UbergraphFlag", "Ubergraph Function") },
			{ FUNC_MulticastDelegate, LOCTEXT("MulticastDelegateFlag", "Multicast Delegate") },
			{ FUNC_Delegate, LOCTEXT("DelegateFlag", "Delegate") },
			{ FUNC_NetServer, LOCTEXT("ServerFlag", "Run on Server") },
			{ FUNC_HasOutParms, LOCTEXT("HasOutParametersFlag", "Has Output Parameters") },
			{ FUNC_HasDefaults, LOCTEXT("HasDefaultsFlag", "Has Defaults") },
			{ FUNC_NetClient, LOCTEXT("ClientFlag", "Run on Owning Client") },
			{ FUNC_DLLImport, LOCTEXT("DllImportFlag", "DLL Import") },
			{ FUNC_BlueprintCallable, LOCTEXT("CallableFlag", "Blueprint Callable") },
			{ FUNC_BlueprintEvent, LOCTEXT("BlueprintEventFlag", "Blueprint Event") },
			{ FUNC_BlueprintPure, LOCTEXT("PureFlag", "Pure") },
			{ FUNC_EditorOnly, LOCTEXT("EditorOnlyFlag", "Editor Only") },
			{ FUNC_Const, LOCTEXT("ConstFlag", "Const") },
			{ FUNC_NetValidate, LOCTEXT("NetValidateFlag", "Network Validation") }
		};
		for (const TPair<uint32, FText> & lFlag : FLAGS)
		{
			if (lChanged & lFlag.Key)
			{
				aAdd(lFlag.Value, DescribeToggle((aBefore & lFlag.Key) != 0), DescribeToggle((aAfter & lFlag.Key) != 0), lFlag.Key);
				lChanged &= ~lFlag.Key;
			}
		}

		while (lChanged)
		{
			const uint32 lBit = 1u << FMath::CountTrailingZeros(lChanged);
			aAdd(FText::Format(LOCTEXT("UnknownFunctionFlag", "Flag bit {0}"),
				FText::FromString(FString::Printf(TEXT("0x%08X"), lBit))),
				DescribeToggle((aBefore & lBit) != 0), DescribeToggle((aAfter & lBit) != 0), lBit);
			lChanged &= ~lBit;
		}
	}

	const UFunction * FindCompiledFunction(const UK2Node_FunctionEntry & aEntry)
	{
		const UEdGraph * const lGraph = aEntry.GetGraph();
		const UBlueprint * const lBlueprint = Cast<UBlueprint>(lGraph->GetOuter());
		const UClass * const lClass = lBlueprint ? lBlueprint->GeneratedClass.Get() : nullptr;
		if (!lClass || lClass->ClassGeneratedBy != lBlueprint || lClass->GetOutermost() != lBlueprint->GetOutermost())
			return nullptr;

		return lClass->FindFunctionByName(lGraph->GetFName(), EIncludeSuperFlag::ExcludeSuper);
	}

	FText DescribeFunctionMetadata(const FProperty & aProperty, const FKismetUserDeclaredFunctionMetadata & aMetadata)
	{
		const void * const lValue = aProperty.ContainerPtrToValuePtr<void>(&aMetadata);
		if (const FBoolProperty * const lBool = CastField<FBoolProperty>(&aProperty))
			return DescribeToggle(lBool->GetPropertyValue(lValue));
		if (const FTextProperty * const lText = CastField<FTextProperty>(&aProperty))
		{
			const FText & lTextValue = lText->GetPropertyValue(lValue);
			if (!lTextValue.IsEmpty())
				return lTextValue;
			return aProperty.GetFName() == TEXT("Category")
				? LOCTEXT("DefaultFunctionCategory", "(default)") : LOCTEXT("EmptyValue", "(empty)");
		}

		FString lOutput;
		aProperty.ExportTextItem_Direct(lOutput, lValue, nullptr, nullptr, PPF_None);
		return lOutput.IsEmpty() ? LOCTEXT("EmptyValue", "(empty)") : FText::FromString(lOutput);
	}

	void AddFunctionMetadataChanges(const FKismetUserDeclaredFunctionMetadata & aBefore,
		const FKismetUserDeclaredFunctionMetadata & aAfter, FAddFunctionMetadata aAdd)
	{
		static const TMap<FName, FText> LABELS = {
			{ TEXT("ToolTip"), LOCTEXT("FunctionDescription", "Description") },
			{ TEXT("CompactNodeTitle"), LOCTEXT("FunctionCompactTitle", "Compact Node Title") },
			{ TEXT("bIsDeprecated"), LOCTEXT("DeprecatedFlag", "Deprecated") },
			{ TEXT("bCallInEditor"), LOCTEXT("CallInEditorFlag", "Call in Editor") },
			{ TEXT("bThreadSafe"), LOCTEXT("ThreadSafeFlag", "Thread Safe") },
			{ TEXT("bIsUnsafeDuringActorConstruction"), LOCTEXT("UnsafeConstructionFlag", "Unsafe During Actor Construction") }
		};
		for (TFieldIterator<FProperty> lProperty(FKismetUserDeclaredFunctionMetadata::StaticStruct()); lProperty; ++lProperty)
		{
			if (lProperty->HasAnyPropertyFlags(CPF_Transient | CPF_Deprecated)
				|| lProperty->GetFName() == TEXT("MetaDataMap") || lProperty->Identical_InContainer(&aBefore, &aAfter))
			{
				continue;
			}

			const FText lBefore = DescribeFunctionMetadata(**lProperty, aBefore);
			const FText lAfter = DescribeFunctionMetadata(**lProperty, aAfter);
			if (!lBefore.EqualTo(lAfter))
			{
				const FText * const lLabel = LABELS.Find(lProperty->GetFName());
				aAdd(lLabel ? *lLabel : lProperty->GetDisplayNameText(), lBefore, lAfter, lProperty->GetFName(), false);
			}
		}

		const TMap<FName, FString> & lBeforeMap = aBefore.GetMetaDataMap();
		const TMap<FName, FString> & lAfterMap = aAfter.GetMetaDataMap();
		TArray<FName> lKeys;
		lBeforeMap.GenerateKeyArray(lKeys);
		for (const auto & lEntry : lAfterMap)
		{
			if (!lBeforeMap.Contains(lEntry.Key))
				lKeys.Add(lEntry.Key);
		}
		lKeys.Sort(FNameLexicalLess());
		for (const FName lKey : lKeys)
		{
			const FString * const lBefore = lBeforeMap.Find(lKey);
			const FString * const lAfter = lAfterMap.Find(lKey);
			if (lBefore && lAfter && lBefore->Equals(*lAfter, ESearchCase::CaseSensitive))
				continue;

			const bool lFieldNotify = lKey == FBlueprintMetadata::MD_FieldNotify;
			const auto lDescribe = [lFieldNotify](const FString * aValue)
			{
				if (aValue && !aValue->IsEmpty())
					return FText::FromString(*aValue);
				if (lFieldNotify)
					return DescribeToggle(aValue != nullptr);
				return aValue ? LOCTEXT("EmptyValue", "(empty)") : LOCTEXT("UnsetMetadata", "Not set");
			};
			const FText lLabel = lFieldNotify ? LOCTEXT("FieldNotifySetting", "Field Notify")
				: FText::Format(LOCTEXT("MetadataKey", "Metadata · {0}"), FText::FromName(lKey));
			aAdd(lLabel, lDescribe(lBefore), lDescribe(lAfter), lKey, true);
		}
	}

	UK2Node_FunctionResult * FindFunctionResult(const UEdGraph & aGraph)
	{
		for (UEdGraphNode * const lNode : aGraph.Nodes)
		{
			if (UK2Node_FunctionResult * const lResult = Cast<UK2Node_FunctionResult>(lNode))
				return lResult;
		}
		return nullptr;
	}

	FText DescribeParameterType(const FEdGraphPinType & aType)
	{
		FEdGraphPinType lDisplayType = aType;
		lDisplayType.bIsReference = false;
		FText lType = UEdGraphSchema_K2::TypeToText(lDisplayType);
		if (aType.bIsConst)
			lType = FText::Format(LOCTEXT("ConstParameterType", "const {0}"), lType);
		if (aType.bIsReference)
			lType = FText::Format(LOCTEXT("ReferenceParameterType", "{0} (by reference)"), lType);
		if (aType.bIsUObjectWrapper)
			lType = FText::Format(LOCTEXT("WrappedParameterType", "{0} (object wrapper)"), lType);
		return lType;
	}

	FString DescribeTypeObject(const UObject * aObject, const UObject * aBlueprint)
	{
		if (!aObject)
			return {};
		if (const UClass * const lClass = Cast<UClass>(aObject); lClass && lClass->ClassGeneratedBy == aBlueprint)
			return TEXT("Self");
		return aObject->GetPathName();
	}

	void AddFunctionParameterChanges(const UK2Node_EditablePinBase * aBefore, const UK2Node_EditablePinBase * aAfter,
		const FText & aSection, FAddFunctionParameterChange aAdd)
	{
		const auto lAdd = [&](const FText & aLabel, const FText & aOld, const FText & aNew,
			EDiffType::Category aCategory = EDiffType::MODIFICATION, FName aDefaultParameter = NAME_None)
		{
			aAdd(aLabel, aOld, aNew, aCategory, aDefaultParameter);
		};
		const auto lIndexPins = [](const UK2Node_EditablePinBase * aNode)
		{
			TMap<FName, const FUserPinInfo *> lPins;
			if (aNode)
			{
				for (const auto & lPin : aNode->UserDefinedPins)
				{
					if (lPin)
						lPins.Add(lPin->PinName, lPin.Get());
				}
			}
			return lPins;
		};
		const auto lOldPins = lIndexPins(aBefore);
		const auto lNewPins = lIndexPins(aAfter);
		if (lOldPins.IsEmpty() && lNewPins.IsEmpty())
			return;

		const FText lMissing = LOCTEXT("MissingValue", "Not present");
		const FText lEmpty = LOCTEXT("EmptyValue", "(empty)");
		TArray<FString> lOldOrder;
		TArray<FString> lNewOrder;
		if (aBefore)
		{
			for (const auto & lOld : aBefore->UserDefinedPins)
			{
				if (!lOld)
					continue;

				const FText lLabel = FText::Format(LOCTEXT("FunctionParameterLabel", "{0} · {1}"),
					aSection, FText::FromName(lOld->PinName));
				const FUserPinInfo * const lNew = lNewPins.FindRef(lOld->PinName);
				const FText lOldType = DescribeParameterType(lOld->PinType);
				if (!lNew)
				{
					lAdd(lLabel, lOldType, lMissing, EDiffType::SUBTRACTION);
					continue;
				}

				lOldOrder.Add(lOld->PinName.ToString());
				const FText lNewType = DescribeParameterType(lNew->PinType);
				if (!lOldType.EqualTo(lNewType))
				{
					lAdd(lLabel, lOldType, lNewType);
				}
				else
				{
					// Display names can match for types from different packages.
					const UObject * const lOldBlueprint = aBefore->GetGraph()->GetOuter();
					const UObject * const lNewBlueprint = aAfter->GetGraph()->GetOuter();
					const auto lCompareTypeObject = [&](const FText & aKind, const UObject * aOldType, const UObject * aNewType)
					{
						const FString lOldPath = DescribeTypeObject(aOldType, lOldBlueprint);
						const FString lNewPath = DescribeTypeObject(aNewType, lNewBlueprint);
						if (lOldPath != lNewPath)
						{
							lAdd(FText::Format(LOCTEXT("FunctionParameterDetail", "{0} · {1}"), lLabel, aKind),
								lOldPath.IsEmpty() ? lMissing : FText::FromString(lOldPath),
								lNewPath.IsEmpty() ? lMissing : FText::FromString(lNewPath));
						}
					};
					lCompareTypeObject(LOCTEXT("ParameterTypePath", "Type path"),
						lOld->PinType.PinSubCategoryObject.Get(), lNew->PinType.PinSubCategoryObject.Get());
					if (lOld->PinType.IsMap() && lNew->PinType.IsMap())
					{
						lCompareTypeObject(LOCTEXT("ParameterValueTypePath", "Map value type path"),
							lOld->PinType.PinValueType.TerminalSubCategoryObject.Get(),
							lNew->PinType.PinValueType.TerminalSubCategoryObject.Get());
					}
				}
				if (!lOld->PinDefaultValue.Equals(lNew->PinDefaultValue, ESearchCase::CaseSensitive))
				{
					lAdd(FText::Format(LOCTEXT("FunctionParameterDetail", "{0} · {1}"), lLabel, LOCTEXT("ParameterDefault", "Default")),
						lOld->PinDefaultValue.IsEmpty() ? lEmpty : FText::FromString(lOld->PinDefaultValue),
						lNew->PinDefaultValue.IsEmpty() ? lEmpty : FText::FromString(lNew->PinDefaultValue),
						EDiffType::MODIFICATION, lOld->PinName);
				}
			}
		}

		if (aAfter)
		{
			for (const auto & lNew : aAfter->UserDefinedPins)
			{
				if (!lNew)
					continue;
				if (lOldPins.Contains(lNew->PinName))
					lNewOrder.Add(lNew->PinName.ToString());
				else
				{
					lAdd(FText::Format(LOCTEXT("FunctionParameterLabel", "{0} · {1}"), aSection, FText::FromName(lNew->PinName)),
						lMissing, DescribeParameterType(lNew->PinType));
				}
			}
		}
		if (lOldOrder != lNewOrder)
		{
			lAdd(FText::Format(LOCTEXT("FunctionParameterOrder", "{0} order"), aSection),
				FText::FromString(FString::Join(lOldOrder, TEXT(", "))), FText::FromString(FString::Join(lNewOrder, TEXT(", "))));
		}
	}

	void AddFunctionDifferences(const FBlueprintGraphPair & aPair, TArray<FDiffSingleResult> & aResults,
		TMap<int32, FBlueprintGraphRevertTarget> & aRevertTargets)
	{
		UK2Node_FunctionEntry * const lOld = FindFunctionEntry(aPair.Revision.Get());
		UK2Node_FunctionEntry * const lNew = FindFunctionEntry(aPair.Working.Get());
		if (!lOld || !lNew)
			return;

		aResults.RemoveAll([&](const FDiffSingleResult & aResult)
		{
			if (aResult.Diff != EDiffType::NODE_PROPERTY || aResult.Node1 != lOld || aResult.Node2 != lNew)
				return false;

			const FString lKey = FTextInspector::GetKey(aResult.DisplayString).Get(FString());
			return lKey == TEXT("DIF_FunctionFlags") || lKey == TEXT("DIF_FunctionMetadata");
		});

		const auto lAddAt = [&](UEdGraphNode * aOldNode, UEdGraphNode * aNewNode,
			const FText & aLabel, const FText & aBefore, const FText & aAfter, EDiffType::Category aCategory,
			FBlueprintGraphRevertTarget aTarget = {})
		{
			if (aTarget.Kind != EBlueprintGraphRevertKind::None)
				aRevertTargets.Add(aResults.Num(), aTarget);
			FDiffSingleResult & lResult = aResults.AddDefaulted_GetRef();
			lResult.Diff = EDiffType::NODE_PROPERTY;
			lResult.Category = aCategory;
			lResult.Node1 = aOldNode;
			lResult.Node2 = aNewNode;
			lResult.DisplayString = FText::Format(LOCTEXT("FunctionSettingDelta", "{0} · {1} → {2}"), aLabel, aBefore, aAfter);
		};
		const uint32 lOldFlags = static_cast<uint32>(lOld->GetExtraFlags());
		const uint32 lNewFlags = static_cast<uint32>(lNew->GetExtraFlags());
		AddFunctionFlagChanges(lOldFlags, lNewFlags, [&](const FText & aLabel, const FText & aBefore, const FText & aAfter, uint32 aMask)
		{
			const bool lSupported = aMask == FUNC_AccessSpecifiers || aMask == FUNC_Const || aMask == FUNC_BlueprintCallable
				|| aMask == FUNC_BlueprintAuthorityOnly || aMask == FUNC_BlueprintCosmetic;
			lAddAt(lOld, lNew, aLabel, aBefore, aAfter, EDiffType::MODIFICATION,
				{ lSupported ? EBlueprintGraphRevertKind::FunctionFlags : EBlueprintGraphRevertKind::None, NAME_None, aMask });
		});
		AddFunctionMetadataChanges(lOld->MetaData, lNew->MetaData,
			[&](const FText & aLabel, const FText & aBefore, const FText & aAfter, FName aMember, bool aMap)
			{
				lAddAt(lOld, lNew, aLabel, aBefore, aAfter, EDiffType::MODIFICATION,
					{ aMap ? EBlueprintGraphRevertKind::FunctionMetadataKey : EBlueprintGraphRevertKind::FunctionMetadata, aMember });
			});
		AddFunctionParameterChanges(lOld, lNew, LOCTEXT("InputParameters", "Inputs"),
			[&](const FText & aLabel, const FText & aBefore, const FText & aAfter, EDiffType::Category aCategory, FName aDefault)
			{
				lAddAt(lOld, lNew, aLabel, aBefore, aAfter, aCategory,
					{ aDefault.IsNone() ? EBlueprintGraphRevertKind::None : EBlueprintGraphRevertKind::ParameterDefault, aDefault });
			});
		UK2Node_FunctionResult * const lOldResult = FindFunctionResult(*lOld->GetGraph());
		UK2Node_FunctionResult * const lNewResult = FindFunctionResult(*lNew->GetGraph());
		AddFunctionParameterChanges(lOldResult, lNewResult, LOCTEXT("OutputParameters", "Outputs"),
			[&](const FText & aLabel, const FText & aBefore, const FText & aAfter, EDiffType::Category aCategory, FName aDefault)
			{
				lAddAt(lOldResult, lNewResult, aLabel, aBefore, aAfter, aCategory,
					{ aDefault.IsNone() ? EBlueprintGraphRevertKind::None : EBlueprintGraphRevertKind::ParameterDefault, aDefault });
			});

		const UFunction * const lOldCompiled = FindCompiledFunction(*lOld);
		const UFunction * const lNewCompiled = FindCompiledFunction(*lNew);
		if (lOldCompiled && lNewCompiled)
		{
			// A changed authored flag already has a row. Compare the remaining bits on each owned compiled function.
			uint32 lCompiledMask = ~(lOldFlags ^ lNewFlags);
			if ((lOldFlags ^ lNewFlags) & FUNC_AccessSpecifiers)
				lCompiledMask &= ~FUNC_AccessSpecifiers;
			AddFunctionFlagChanges(lOldCompiled->FunctionFlags & lCompiledMask, lNewCompiled->FunctionFlags & lCompiledMask,
				[&](const FText & aLabel, const FText & aBefore, const FText & aAfter, uint32)
				{
					lAddAt(lOld, lNew, FText::Format(LOCTEXT("CompiledFunctionSetting", "Compiled · {0}"), aLabel),
						aBefore, aAfter, EDiffType::MODIFICATION);
				});
		}
	}

	FBlueprintGraphRevertTarget DescribeGraphRevert(const FDiffSingleResult & aResult, TArray<FHistoricTextFormatData> & aFormatData)
	{
		switch (aResult.Diff)
		{
		case EDiffType::NODE_MOVED: return { EBlueprintGraphRevertKind::Position };
		case EDiffType::NODE_COMMENT: return { EBlueprintGraphRevertKind::Comment };
		case EDiffType::NODE_ADDED: return { EBlueprintGraphRevertKind::AddedNode };
		case EDiffType::NODE_REMOVED: return { EBlueprintGraphRevertKind::RemovedNode };
		case EDiffType::PIN_DEFAULT_VALUE:
		case EDiffType::PIN_LINKEDTO_NUM_INC:
		case EDiffType::PIN_LINKEDTO_NUM_DEC:
		case EDiffType::PIN_LINKEDTO_NODE:
		case EDiffType::PIN_LINKEDTO_PIN:
			if (aResult.Pin1 && aResult.Pin2)
				return { aResult.Diff == EDiffType::PIN_DEFAULT_VALUE ? EBlueprintGraphRevertKind::PinDefault : EBlueprintGraphRevertKind::Link,
					NAME_None, 0, aResult.Pin1->PinId, aResult.Pin2->PinId, aResult.Diff };
			break;
		case EDiffType::NODE_PROPERTY:
			if (Cast<UK2Node_MathExpression>(aResult.Node1) && Cast<UK2Node_MathExpression>(aResult.Node2))
			{
				aFormatData.Reset();
				FTextInspector::GetHistoricFormatData(aResult.DisplayString, aFormatData);
				if (!aFormatData.IsEmpty() && FTextInspector::GetKey(aFormatData.Last().SourceFmt.GetSourceText()).Get(FString()) == TEXT("DIF_MathExpression"))
					return { EBlueprintGraphRevertKind::MathExpression };
			}
			break;
		default:
			break;
		}
		return {};
	}

	FText FormatLocalVariableRename(const FText & aBefore, const FText & aAfter)
	{
		return FText::Format(LOCTEXT("LocalRenamed", "Rename local variable: {0} -> {1}"), aBefore, aAfter);
	}

	FBlueprintLocalVariableTarget DescribeLocalVariableDiff(FDiffSingleResult & aResult,
		TArray<FHistoricTextFormatData> & aFormatData)
	{
		if (aResult.Diff != EDiffType::NODE_PROPERTY)
			return {};
		const auto * const lRevisionEntry = Cast<UK2Node_FunctionEntry>(aResult.Node1);
		const auto * const lWorkingEntry = Cast<UK2Node_FunctionEntry>(aResult.Node2);
		if (!lRevisionEntry || !lWorkingEntry)
			return {};

		aFormatData.Reset();
		FTextInspector::GetHistoricFormatData(aResult.DisplayString, aFormatData);
		if (aFormatData.IsEmpty())
			return {};

		const FHistoricTextFormatData & lFormat = aFormatData.Last();
		const FString lKey = FTextInspector::GetKey(lFormat.SourceFmt.GetSourceText()).Get(FString());
		if (!lKey.StartsWith(TEXT("DIF_FunctionLocalVariable"), ESearchCase::CaseSensitive))
			return {};

		// UE 5.6 omits the category, field and variable identity from these diff results.
		const bool lRemoved = lKey == TEXT("DIF_FunctionLocalVariableRemoved");
		const bool lAdded = lKey == TEXT("DIF_FunctionLocalVariableAdded");
		aResult.Category = lRemoved ? EDiffType::SUBTRACTION : lAdded ? EDiffType::ADDITION : EDiffType::MODIFICATION;

		static const TMap<FString, TPair<FName, FText>> CHANGES {
			{ TEXT("DIF_FunctionLocalVariableAdded"), { NAME_None, LOCTEXT("LocalAdded", "Local variable {1} added") } },
			{ TEXT("DIF_FunctionLocalVariableRemoved"), { NAME_None, LOCTEXT("LocalRemoved", "Local variable {1} removed") } },
			{ TEXT("DIF_FunctionLocalVariableTypeChange"), { GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType),
				LOCTEXT("LocalType", "Local variable {1} changed type from {2} to {3}") } },
			{ TEXT("DIF_FunctionLocalVariableCategoryChange"), { GET_MEMBER_NAME_CHECKED(FBPVariableDescription, Category),
				LOCTEXT("LocalCategory", "Local variable {1} changed category from {2} to {3}") } },
			{ TEXT("DIF_FunctionLocalVariableFlagChange"), { GET_MEMBER_NAME_CHECKED(FBPVariableDescription, PropertyFlags),
				LOCTEXT("LocalFlags", "Local variable {1} changed property flags") } },
			{ TEXT("DIF_FunctionLocalVariableRepNotifyFuncChange"), { GET_MEMBER_NAME_CHECKED(FBPVariableDescription, RepNotifyFunc),
				LOCTEXT("LocalRepNotify", "Local variable {1} changed RepNotifyFunc") } },
			{ TEXT("DIF_FunctionLocalVariableRepConditionChange"), { GET_MEMBER_NAME_CHECKED(FBPVariableDescription, ReplicationCondition),
				LOCTEXT("LocalReplicationCondition", "Local variable {1} changed ReplicationCondition") } },
			{ TEXT("DIF_FunctionLocalVariableDefaultValueChange"), { GET_MEMBER_NAME_CHECKED(FBPVariableDescription, DefaultValue),
				LOCTEXT("LocalDefault", "Local variable {1} changed default value from '{2}' to '{3}'") } },
		};
		const TPair<FName, FText> * const lChange = CHANGES.Find(lKey);
		const bool lRenamed = lKey == TEXT("DIF_FunctionLocalVariableNameChange");
		const FName lField = lRenamed ? GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarName)
			: lChange ? lChange->Key : NAME_None;
		const FFormatArgumentValue * const lNameArgument = lFormat.Arguments.Find(lRenamed ? TEXT("2") : TEXT("1"));
		if (!lNameArgument || lNameArgument->GetType() != EFormatArgumentType::Text)
			return {};

		const FText & lNameText = lNameArgument->GetTextValue();
		if (lRenamed)
		{
			const FFormatArgumentValue * const lOldName = lFormat.Arguments.Find(TEXT("1"));
			if (lOldName && lOldName->GetType() == EFormatArgumentType::Text)
				aResult.DisplayString = FormatLocalVariableRename(lOldName->GetTextValue(), lNameText);
		}
		else if (lChange)
		{
			FFormatNamedArguments lArguments = lFormat.Arguments;
			lArguments.Add(TEXT("1"), FText::Format(LOCTEXT("LocalVariableName", "<< {0} >>"), lNameText));
			aResult.DisplayString = FText::Format(lChange->Value, lArguments);
		}
		const FName lName(*lNameText.ToString());
		const auto & lVariables = lRemoved ? lRevisionEntry->LocalVariables : lWorkingEntry->LocalVariables;
		const FBPVariableDescription * const lVariable = lVariables.FindByPredicate(
			[lName](const FBPVariableDescription & aVariable) { return aVariable.VarName == lName; });
		return lVariable ? FBlueprintLocalVariableTarget{ lVariable->VarGuid, lField, aResult.Category } : FBlueprintLocalVariableTarget{};
	}

	void AddLocalVariableCaseChanges(const FBlueprintGraphPair & aPair, TArray<FBlueprintNodeDifference> & aDifferences)
	{
		UK2Node_FunctionEntry * const lRevision = FindFunctionEntry(aPair.Revision.Get());
		UK2Node_FunctionEntry * const lWorking = FindFunctionEntry(aPair.Working.Get());
		if (!lRevision || !lWorking || lRevision->LocalVariables.IsEmpty() || lWorking->LocalVariables.IsEmpty())
			return;

		TMap<FGuid, FName> lRevisionNames;
		lRevisionNames.Reserve(lRevision->LocalVariables.Num());
		for (const FBPVariableDescription & lVariable : lRevision->LocalVariables)
		{
			if (lVariable.VarGuid.IsValid())
				lRevisionNames.Add(lVariable.VarGuid, lVariable.VarName);
		}

		// UE's local-variable diff uses FName equality, which ignores spelling case.
		for (const FBPVariableDescription & lVariable : lWorking->LocalVariables)
		{
			const FName * const lOldName = lRevisionNames.Find(lVariable.VarGuid);
			if (!lOldName || *lOldName != lVariable.VarName || lOldName->IsEqual(lVariable.VarName, ENameCase::CaseSensitive))
				continue;

			FDiffSingleResult lResult;
			lResult.Diff = EDiffType::NODE_PROPERTY;
			lResult.Category = EDiffType::MODIFICATION;
			lResult.DisplayString = FormatLocalVariableRename(FText::FromName(*lOldName), FText::FromName(lVariable.VarName));
			aDifferences.Add({ lRevision, lWorking, MoveTemp(lResult), { lVariable.VarGuid, NAME_None, EDiffType::MODIFICATION } });
		}
	}

	FText ExportValue(const FResolvedProperty & aValue)
	{
		if (!aValue.Property || !aValue.Object)
			return LOCTEXT("MissingValue", "Not present");

		FString lOutput;
		const void * const lData = aValue.Property->ContainerPtrToValuePtr<void>(aValue.Object);
		aValue.Property->ExportTextItem_Direct(lOutput, lData, nullptr, nullptr, PPF_None);
		return lOutput.IsEmpty() ? LOCTEXT("EmptyValue", "(empty)") : FText::FromString(lOutput);
	}

	void AddPropertyChanges(TArray<FBlueprintSettingChange> & aChanges, const FText & aSection,
		const UStruct * aRevisionType, const void * aRevision, const UObject * aRevisionOuter,
		const UStruct * aWorkingType, const void * aWorking, const UObject * aWorkingOuter,
		FBlueprintSettingTarget aTarget = {})
	{
		TArray<FSingleObjectDiffEntry> lProperties;
		DiffUtils::CompareUnrelatedStructs(aRevisionType, aRevision, aRevisionOuter,
			aWorkingType, aWorking, aWorkingOuter, lProperties);
		TArray<FPropertySoftPath> lReportedMaps;
		TSet<FName> lReportedRoots;
		for (const FSingleObjectDiffEntry & lProperty : lProperties)
		{
			if (aTarget.Kind != EBlueprintSettingKind::None)
			{
				const FPropertySoftPath lRoot = lProperty.Identifier.GetRootProperty(1);
				const FResolvedProperty lOld = lRoot.Resolve(aRevisionType, aRevision);
				const FResolvedProperty lNew = lRoot.Resolve(aWorkingType, aWorking);
				const FProperty * const lPropertyRoot = lNew.Property ? lNew.Property : lOld.Property;
				if (!lPropertyRoot || lReportedRoots.Contains(lPropertyRoot->GetFName()))
					continue;
				aTarget.Property = lPropertyRoot->GetFName();
				if (aTarget.Kind == EBlueprintSettingKind::MemberProperty
					&& (aTarget.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, Category)
						|| aTarget.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, MetaDataArray)
						|| aTarget.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType)))
				{
					continue;
				}
				lReportedRoots.Add(aTarget.Property);
				aChanges.Add({ FText::Format(LOCTEXT("SectionProperty", "{0} · {1}"), aSection,
					FText::FromString(lRoot.ToDisplayName())), ExportValue(lOld), ExportValue(lNew), aTarget,
					lOld.Property && !lNew.Property });
				continue;
			}

			FPropertySoftPath lDisplayPath = lProperty.Identifier;
			bool lWholeMap = false;
			for (int32 lDepth = 1; ; ++lDepth)
			{
				const FPropertySoftPath lPrefix = lProperty.Identifier.GetRootProperty(lDepth);
				if (!lProperty.Identifier.IsSubPropertyMatch(lPrefix))
					break;
				if (CastField<FMapProperty>(lPrefix.Resolve(aRevisionType, aRevision).Property)
					|| CastField<FMapProperty>(lPrefix.Resolve(aWorkingType, aWorking).Property))
				{
					lDisplayPath = lPrefix;
					lWholeMap = true;
					break;
				}
			}
			// UE resolves indexed map leaves as values, even when the changed leaf is a key.
			if (lWholeMap && lReportedMaps.Contains(lDisplayPath))
				continue;
			if (lWholeMap)
				lReportedMaps.Add(lDisplayPath);
			aChanges.Add({
				FText::Format(LOCTEXT("SectionProperty", "{0} · {1}"), aSection,
					FText::FromString(lDisplayPath.ToDisplayName())),
				ExportValue(!lWholeMap && lProperty.DiffType == EPropertyDiffType::PropertyAddedToB
					? FResolvedProperty() : lDisplayPath.Resolve(aRevisionType, aRevision)),
				ExportValue(!lWholeMap && lProperty.DiffType == EPropertyDiffType::PropertyAddedToA
					? FResolvedProperty() : lDisplayPath.Resolve(aWorkingType, aWorking)),
				{}, !lWholeMap && lProperty.DiffType == EPropertyDiffType::PropertyAddedToA
			});
		}
	}

	void AddMemberDescriptionChanges(TArray<FBlueprintSettingChange> & aChanges,
		const FBPVariableDescription & aRevision, const FBPVariableDescription & aWorking, bool aIsDispatcher)
	{
		const FText lName = FText::FromName(aWorking.VarName);
		const FText & lOldCategory = aRevision.Category.IsEmpty() ? UEdGraphSchema_K2::VR_DefaultCategory : aRevision.Category;
		const FText & lNewCategory = aWorking.Category.IsEmpty() ? UEdGraphSchema_K2::VR_DefaultCategory : aWorking.Category;
		if (!lOldCategory.EqualTo(lNewCategory))
		{
			aChanges.Add({ FText::Format(LOCTEXT("VariableCategoryDiff", "{0} · Category: {1} → {2}"), lName, lOldCategory, lNewCategory),
				lOldCategory, lNewCategory, { EBlueprintSettingKind::MemberProperty, aWorking.VarName,
					GET_MEMBER_NAME_CHECKED(FBPVariableDescription, Category), aIsDispatcher } });
		}

		TSet<FName> lMetadataKeys;
		for (const FBPVariableMetaDataEntry & lEntry : aRevision.MetaDataArray)
			lMetadataKeys.Add(lEntry.DataKey);
		for (const FBPVariableMetaDataEntry & lEntry : aWorking.MetaDataArray)
			lMetadataKeys.Add(lEntry.DataKey);
		TArray<FName> lKeys = lMetadataKeys.Array();
		lKeys.Sort(FNameLexicalLess());
		for (const FName lKey : lKeys)
		{
			const int32 lOldIndex = aRevision.FindMetaDataEntryIndexForKey(lKey);
			const int32 lNewIndex = aWorking.FindMetaDataEntryIndexForKey(lKey);
			const FString * const lOld = lOldIndex != INDEX_NONE ? &aRevision.MetaDataArray[lOldIndex].DataValue : nullptr;
			const FString * const lNew = lNewIndex != INDEX_NONE ? &aWorking.MetaDataArray[lNewIndex].DataValue : nullptr;
			FText lLabel = FText::FromName(lKey);
			FText lBefore;
			FText lAfter;
			if (lKey == FBlueprintMetadata::MD_Private)
			{
				const bool lWasPrivate = lOld && lOld->Equals(TEXT("true"), ESearchCase::IgnoreCase);
				const bool lIsPrivate = lNew && lNew->Equals(TEXT("true"), ESearchCase::IgnoreCase);
				if (lWasPrivate == lIsPrivate)
					continue;

				const FText lTrue = LOCTEXT("VariableMetadataTrue", "true");
				const FText lFalse = LOCTEXT("VariableMetadataFalse", "false");
				lLabel = LOCTEXT("PrivateVariable", "Private variable");
				lBefore = lWasPrivate ? lTrue : lFalse;
				lAfter = lIsPrivate ? lTrue : lFalse;
			}
			else
			{
				if (lOld && lNew && lOld->Equals(*lNew, ESearchCase::CaseSensitive))
					continue;

				const auto lDescribe = [](const FString * aValue)
				{
					if (!aValue)
						return LOCTEXT("UnsetMetadata", "Not set");
					return aValue->IsEmpty() ? LOCTEXT("EmptyValue", "(empty)") : FText::FromString(*aValue);
				};
				lBefore = lDescribe(lOld);
				lAfter = lDescribe(lNew);
			}
			aChanges.Add({ FText::Format(LOCTEXT("VariableMetadataDiff", "{0} · {1}: {2} → {3}"), lName, lLabel, lBefore, lAfter),
				MoveTemp(lBefore), MoveTemp(lAfter), { EBlueprintSettingKind::MemberMetadata, aWorking.VarName, lKey, aIsDispatcher } });
		}
	}

	TConstArrayView<TSharedPtr<FUserPinInfo>> GetDispatcherParameters(const UEdGraph & aGraph)
	{
		for (const UEdGraphNode * const lNode : aGraph.Nodes)
		{
			if (const UK2Node_FunctionEntry * const lEntry = Cast<UK2Node_FunctionEntry>(lNode))
				return lEntry->UserDefinedPins;
		}
		return {};
	}

	FString GetOriginalObjectPath(const UObject * aObject, const UPackage & aGraphPackage, FName aSourcePackage)
	{
		if (!aObject)
			return {};
		if (!aSourcePackage.IsNone() && aObject->GetOutermost() == &aGraphPackage)
		{
			if (aObject == &aGraphPackage)
				return aSourcePackage.ToString();
			return aSourcePackage.ToString() + TEXT(".") + aObject->GetPathName(&aGraphPackage);
		}
		return aObject->GetPathName();
	}

	bool HaveSameOriginalObjectPath(const UObject & aRevision, const UObject & aWorking,
		const UPackage & aRevisionPackage, FName aRevisionSourcePackage)
	{
		return aRevision.GetClass() == aWorking.GetClass()
			&& GetOriginalObjectPath(&aRevision, aRevisionPackage, aRevisionSourcePackage).Equals(aWorking.GetPathName(), ESearchCase::CaseSensitive);
	}

	bool IsEquivalentPinDefaultChange(const FDiffSingleResult & aResult, FName aRevisionSourcePackage)
	{
		if (aRevisionSourcePackage.IsNone() || aResult.Diff != EDiffType::PIN_DEFAULT_VALUE || !aResult.Pin1 || !aResult.Pin2)
			return false;

		const UObject * const lRevision = aResult.Pin1->DefaultObject;
		const UObject * const lWorking = aResult.Pin2->DefaultObject;
		return lRevision && lWorking && HaveSameOriginalObjectPath(*lRevision, *lWorking,
			*aResult.Pin1->GetOwningNode()->GetOutermost(), aRevisionSourcePackage);
	}

	void AlignRevisionPinTypeReferences(FEdGraphPinType & aBefore, const FEdGraphPinType & aWorking,
		const UPackage & aRevisionPackage, FName aRevisionSourcePackage)
	{
		const auto lSameObject = [&](const UObject * aOld, const UObject * aNew)
		{
			return aOld && aNew && aOld != aNew && HaveSameOriginalObjectPath(*aOld, *aNew, aRevisionPackage, aRevisionSourcePackage);
		};

		// Revision loading remaps its own package to /Temp/Diff. Match references using
		// their original paths before comparing the type's other fields.
		if (lSameObject(aBefore.PinSubCategoryObject.Get(), aWorking.PinSubCategoryObject.Get()))
			aBefore.PinSubCategoryObject = aWorking.PinSubCategoryObject;
		if (lSameObject(aBefore.PinValueType.TerminalSubCategoryObject.Get(), aWorking.PinValueType.TerminalSubCategoryObject.Get()))
			aBefore.PinValueType.TerminalSubCategoryObject = aWorking.PinValueType.TerminalSubCategoryObject;
		if (lSameObject(aBefore.PinSubCategoryMemberReference.MemberParent, aWorking.PinSubCategoryMemberReference.MemberParent))
			aBefore.PinSubCategoryMemberReference.MemberParent = aWorking.PinSubCategoryMemberReference.MemberParent;
	}

	bool AreDispatcherPinTypesEqual(const FEdGraphPinType & aBefore, const FEdGraphPinType & aWorking,
		const UPackage & aRevisionPackage, FName aRevisionSourcePackage)
	{
		FEdGraphPinType lBefore = aBefore;
		AlignRevisionPinTypeReferences(lBefore, aWorking, aRevisionPackage, aRevisionSourcePackage);
		return lBefore == aWorking && lBefore.bIsUObjectWrapper == aWorking.bIsUObjectWrapper
			&& lBefore.PinValueType.bTerminalIsUObjectWrapper == aWorking.PinValueType.bTerminalIsUObjectWrapper;
	}

	bool AreVariableTypesEqual(const FEdGraphPinType & aRevision, const FEdGraphPinType & aWorking,
		const UPackage & aRevisionPackage, FName aRevisionSourcePackage)
	{
		FEdGraphPinType lBefore = aRevision;
		AlignRevisionPinTypeReferences(lBefore, aWorking, aRevisionPackage, aRevisionSourcePackage);
		return FEdGraphPinType::StaticStruct()->CompareScriptStruct(&lBefore, &aWorking, PPF_None);
	}

	const UEdGraphPin * FindUnmatchedLink(const UEdGraphPin & aBefore, const UEdGraphPin & aAfter)
	{
		for (const UEdGraphPin * const lLink : aBefore.LinkedTo)
		{
			if (lLink && !aAfter.LinkedTo.ContainsByPredicate([lLink](const UEdGraphPin * aOther)
			{
				return aOther && aOther->PinId == lLink->PinId
					&& FGraphDiffControl::IsNodeMatch(lLink->GetOwningNode(), aOther->GetOwningNode(), true);
			}))
			{
				return lLink;
			}
		}
		return nullptr;
	}

	void DiffReorderedPin(UEdGraphPin & aRevision, UEdGraphPin & aWorking, FName aRevisionSourcePackage, TArray<FDiffSingleResult> & aResults)
	{
		const FText lPinName = FText::FromName(aWorking.PinName);
		const auto lAdd = [&](EDiffType::Type aType, EDiffType::Category aCategory, FText aLabel)
		{
			FDiffSingleResult & lResult = aResults.AddDefaulted_GetRef();
			lResult.Diff = aType;
			lResult.Category = aCategory;
			lResult.Pin1 = &aRevision;
			lResult.Pin2 = &aWorking;
			lResult.DisplayString = MoveTemp(aLabel);
			lResult.ToolTip = lResult.DisplayString;
		};

		if (!AreVariableTypesEqual(aRevision.PinType, aWorking.PinType, *aRevision.GetOwningNode()->GetOutermost(), aRevisionSourcePackage))
		{
			lAdd(EDiffType::PIN_TYPE_CATEGORY, EDiffType::MODIFICATION,
				FText::Format(LOCTEXT("ReorderedPinType", "Pin Type '{0}' ['{1}' -> '{2}']"), lPinName,
					UEdGraphSchema_K2::TypeToText(aRevision.PinType), UEdGraphSchema_K2::TypeToText(aWorking.PinType)));
		}
		if (aRevision.LinkedTo.Num() != aWorking.LinkedTo.Num())
		{
			const bool lAdded = aWorking.LinkedTo.Num() > aRevision.LinkedTo.Num();
			lAdd(lAdded ? EDiffType::PIN_LINKEDTO_NUM_INC : EDiffType::PIN_LINKEDTO_NUM_DEC,
				lAdded ? EDiffType::ADDITION : EDiffType::SUBTRACTION,
				FText::Format(lAdded ? LOCTEXT("ReorderedPinAddedLink", "Added Link to '{0}'")
					: LOCTEXT("ReorderedPinRemovedLink", "Removed Link to '{0}'"), lPinName));
		}
		else if (const UEdGraphPin * const lOldLink = FindUnmatchedLink(aRevision, aWorking))
		{
			const UEdGraphPin * const lNewLink = FindUnmatchedLink(aWorking, aRevision);
			const auto lEndpoint = [](const UEdGraphPin & aPin)
			{
				return FText::Format(LOCTEXT("ReorderedPinEndpoint", "{0}.{1}"),
					aPin.GetOwningNode()->GetNodeTitle(ENodeTitleType::ListView), FText::FromName(aPin.PinName));
			};
			lAdd(EDiffType::PIN_LINKEDTO_NODE, EDiffType::MODIFICATION,
				lNewLink ? FText::Format(LOCTEXT("ReorderedPinMovedLink", "Link Moved '{0}' ['{1}' -> '{2}']"),
					lPinName, lEndpoint(*lOldLink), lEndpoint(*lNewLink))
					: FText::Format(LOCTEXT("ReorderedPinChangedLinks", "Changed links for '{0}'"), lPinName));
		}
		if (const UEdGraphSchema * const lSchema = aRevision.GetSchema(); aWorking.LinkedTo.IsEmpty() && lSchema
			&& !lSchema->DoesDefaultValueMatch(aRevision, aWorking.GetDefaultAsString()))
		{
			lAdd(EDiffType::PIN_DEFAULT_VALUE, EDiffType::MODIFICATION,
				FText::Format(LOCTEXT("ReorderedPinDefault", "Pin Default '{0}' '{1}' -> '{2}'"), lPinName,
					FText::FromString(aRevision.GetDefaultAsString()), FText::FromString(aWorking.GetDefaultAsString())));
		}
	}

	void RepairReorderedPinDifferences(const FBlueprintGraphPair & aPair, FName aRevisionSourcePackage, TArray<FDiffSingleResult> & aResults)
	{
		const UEdGraph * const lRevision = aPair.Revision.Get();
		const UEdGraph * const lWorking = aPair.Working.Get();
		if (!lRevision || !lWorking)
			return;

		TMap<FGuid, UEdGraphNode *> lWorkingNodes;
		lWorkingNodes.Reserve(lWorking->Nodes.Num());
		for (UEdGraphNode * const lNode : lWorking->Nodes)
		{
			if (lNode && lNode->NodeGuid.IsValid())
				lWorkingNodes.Add(lNode->NodeGuid, lNode);
		}
		const auto lVisiblePins = [](const UEdGraphNode & aNode)
		{
			TArray<UEdGraphPin *, TInlineAllocator<8>> lPins;
			for (UEdGraphPin * const lPin : aNode.Pins)
			{
				if (lPin && !lPin->bHidden)
					lPins.Add(lPin);
			}
			return lPins;
		};

		TMap<UEdGraphPin *, UEdGraphPin *> lCorrectedPins;
		for (const UEdGraphNode * const lOldNode : lRevision->Nodes)
		{
			UEdGraphNode * const lNewNode = lOldNode ? lWorkingNodes.FindRef(lOldNode->NodeGuid) : nullptr;
			if (!lNewNode || lOldNode->GetClass() != lNewNode->GetClass())
				continue;
			const auto lOldPins = lVisiblePins(*lOldNode);
			const auto lNewPins = lVisiblePins(*lNewNode);
			if (lOldPins.Num() != lNewPins.Num())
				continue;

			bool lReordered = false;
			for (int32 lIndex = 0; lIndex < lOldPins.Num(); ++lIndex)
				lReordered |= lOldPins[lIndex]->PinId != lNewPins[lIndex]->PinId;
			if (!lReordered)
				continue;

			// A change to input or output order can matter to the node. Only repair interleaving.
			const auto lIdsForDirection = [](const auto & aPins, EEdGraphPinDirection aDirection)
			{
				TArray<FGuid, TInlineAllocator<8>> lIds;
				for (const UEdGraphPin * const lPin : aPins)
				{
					if (lPin->Direction == aDirection)
						lIds.Add(lPin->PinId);
				}
				return lIds;
			};
			if (lIdsForDirection(lOldPins, EGPD_Input) != lIdsForDirection(lNewPins, EGPD_Input)
				|| lIdsForDirection(lOldPins, EGPD_Output) != lIdsForDirection(lNewPins, EGPD_Output))
			{
				continue;
			}

			TMap<FGuid, UEdGraphPin *> lNewById;
			for (UEdGraphPin * const lPin : lNewPins)
				lNewById.Add(lPin->PinId, lPin);
			if (lNewById.Num() != lNewPins.Num() || lNewById.Contains(FGuid()))
				continue;

			// Only replace positional comparisons when both visible pin sets have the same identities.
			TArray<TPair<UEdGraphPin *, UEdGraphPin *>, TInlineAllocator<8>> lMovedPairs;
			for (int32 lIndex = 0; lIndex < lOldPins.Num(); ++lIndex)
			{
				UEdGraphPin * const lOldPin = lOldPins[lIndex];
				UEdGraphPin * lMatchingPin = nullptr;
				if (!lNewById.RemoveAndCopyValue(lOldPin->PinId, lMatchingPin))
					break;
				if (lMatchingPin != lNewPins[lIndex])
					lMovedPairs.Emplace(lOldPin, lMatchingPin);
			}
			if (lNewById.IsEmpty())
			{
				for (const auto & lPair : lMovedPairs)
					lCorrectedPins.Add(lPair.Key, lPair.Value);
			}
		}
		if (lCorrectedPins.IsEmpty())
			return;

		aResults.RemoveAll([&](const FDiffSingleResult & aResult)
		{
			const UEdGraphPin * const lMatchedPin = lCorrectedPins.FindRef(aResult.Pin1);
			return lMatchedPin && aResult.Pin2 && aResult.Pin2->GetOwningNode() == lMatchedPin->GetOwningNode()
				&& aResult.Diff >= EDiffType::PIN_LINKEDTO_NUM_DEC && aResult.Diff <= EDiffType::PIN_LINKEDTO_PIN;
		});
		for (const auto & lPair : lCorrectedPins)
			DiffReorderedPin(*lPair.Key, *lPair.Value, aRevisionSourcePackage, aResults);
	}

	bool IsEquivalentLocalVariableTypeChange(const FDiffSingleResult & aResult,
		const FBlueprintLocalVariableTarget & aTarget, FName aRevisionSourcePackage)
	{
		if (aRevisionSourcePackage.IsNone() || !aTarget.Variable.IsValid()
			|| aTarget.Property != GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType))
		{
			return false;
		}

		const auto * const lRevisionEntry = Cast<UK2Node_FunctionEntry>(aResult.Node1);
		const auto * const lWorkingEntry = Cast<UK2Node_FunctionEntry>(aResult.Node2);
		if (!lRevisionEntry || !lWorkingEntry)
			return false;

		const auto lByGuid = [&aTarget](const FBPVariableDescription & aVariable) { return aVariable.VarGuid == aTarget.Variable; };
		const FBPVariableDescription * const lRevision = lRevisionEntry->LocalVariables.FindByPredicate(lByGuid);
		const FBPVariableDescription * const lWorking = lWorkingEntry->LocalVariables.FindByPredicate(lByGuid);
		return lRevision && lWorking
			&& AreVariableTypesEqual(lRevision->VarType, lWorking->VarType, *lRevisionEntry->GetOutermost(), aRevisionSourcePackage);
	}

	void AddMemberTypeChange(TArray<FBlueprintSettingChange> & aChanges, const FBPVariableDescription & aRevision,
		const FBPVariableDescription & aWorking, const UPackage & aRevisionPackage, FName aRevisionSourcePackage, bool aIsDispatcher)
	{
		if (AreVariableTypesEqual(aRevision.VarType, aWorking.VarType, aRevisionPackage, aRevisionSourcePackage))
			return;

		const FName lType = GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType);
		const FProperty * const lField = FindFProperty<FProperty>(FBPVariableDescription::StaticStruct(), lType);
		aChanges.Add({ FText::Format(LOCTEXT("SectionProperty", "{0} · {1}"), FText::FromName(aWorking.VarName), FText::FromName(lType)),
			ExportValue(FResolvedProperty(&aRevision, lField)), ExportValue(FResolvedProperty(&aWorking, lField)),
			{ EBlueprintSettingKind::MemberProperty, aWorking.VarName, lType, aIsDispatcher } });
	}

	bool HasDispatcherChanges(const UEdGraph & aBefore, const UEdGraph & aWorking, FName aRevisionSourcePackage)
	{
		const auto lBefore = GetDispatcherParameters(aBefore);
		const auto lWorking = GetDispatcherParameters(aWorking);
		if (lBefore.Num() != lWorking.Num())
			return true;

		for (int32 lIndex = 0; lIndex < lBefore.Num(); ++lIndex)
		{
			const FUserPinInfo * const lOld = lBefore[lIndex].Get();
			const FUserPinInfo * const lNew = lWorking[lIndex].Get();
			if (bool(lOld) != bool(lNew) || (lOld && (lOld->PinName != lNew->PinName
				|| !AreDispatcherPinTypesEqual(lOld->PinType, lNew->PinType, *aBefore.GetOutermost(), aRevisionSourcePackage)
				|| lOld->DesiredPinDirection != lNew->DesiredPinDirection
				|| lOld->PinDefaultValue != lNew->PinDefaultValue)))
				return true;
		}
		return false;
	}

	FText DescribeDispatcher(const UEdGraph * aGraph, bool aShowPaths = false, FName aSourcePackage = NAME_None)
	{
		if (!aGraph)
			return LOCTEXT("MissingValue", "Not present");
		TArray<FString> lParameters;
		for (const TSharedPtr<FUserPinInfo> & lPin : GetDispatcherParameters(*aGraph))
		{
			if (lPin)
			{
				FString & lDescription = lParameters.Add_GetRef(FString::Printf(TEXT("%s: %s"),
					*lPin->PinName.ToString(), *DescribeParameterType(lPin->PinType).ToString()));
				if (aShowPaths)
				{
					const FString lTypePath = GetOriginalObjectPath(lPin->PinType.PinSubCategoryObject.Get(), *aGraph->GetOutermost(), aSourcePackage);
					const FString lValuePath = GetOriginalObjectPath(lPin->PinType.PinValueType.TerminalSubCategoryObject.Get(),
						*aGraph->GetOutermost(), aSourcePackage);
					for (const FString * lPath : { &lTypePath, &lValuePath })
					{
						if (!lPath->IsEmpty())
							lDescription += TEXT(" [") + *lPath + TEXT("]");
					}
				}
				if (!lPin->PinDefaultValue.IsEmpty())
					lDescription += TEXT(" = ") + lPin->PinDefaultValue;
			}
		}
		return lParameters.IsEmpty() ? LOCTEXT("NoDispatcherParameters", "No parameters")
			: FText::FromString(FString::Join(lParameters, TEXT("\n")));
	}

	TMap<const UWidget *, FText> DescribeNamedSlots(const UWidgetTree & aTree, const TArray<UWidget *> & aWidgets)
	{
		TMap<const UWidget *, FText> lSlots;
		const auto lAddSlots = [&lSlots](const INamedSlotInterface & aHost, const FText & aHostName)
		{
			TArray<FName> lNames;
			aHost.GetSlotNames(lNames);
			for (const FName lSlotName : lNames)
			{
				if (const UWidget * const lContent = aHost.GetContentForSlot(lSlotName))
				{
					lSlots.Add(lContent, FText::Format(LOCTEXT("NamedSlotPath", "{0} / {1}"),
						aHostName, FText::FromName(lSlotName)));
				}
			}
		};
		lAddSlots(aTree, LOCTEXT("InheritedSlots", "Inherited slots"));
		for (const UWidget * const lWidget : aWidgets)
		{
			if (const INamedSlotInterface * const lHost = Cast<INamedSlotInterface>(lWidget))
				lAddSlots(*lHost, FText::FromName(lWidget->GetFName()));
		}
		return lSlots;
	}

	TMap<const UWidget *, int32> IndexPanelChildren(const TArray<UWidget *> & aWidgets)
	{
		TMap<const UWidget *, int32> lIndices;
		for (const UWidget * lWidget : aWidgets)
		{
			if (const UPanelWidget * const lPanel = Cast<UPanelWidget>(lWidget))
			{
				for (int32 lIndex = 0; lIndex < lPanel->GetChildrenCount(); ++lIndex)
					lIndices.Add(lPanel->GetChildAt(lIndex), lIndex + 1);
			}
		}
		return lIndices;
	}

	FText DescribeWidgetPosition(const UWidget & aWidget, const TMap<const UWidget *, FText> & aNamedSlots,
		const TMap<const UWidget *, int32> & aIndices)
	{
		if (const FText * const lSlot = aNamedSlots.Find(&aWidget))
			return *lSlot;
		if (UPanelWidget * const lParent = aWidget.GetParent())
		{
			return FText::Format(LOCTEXT("PanelWidgetPosition", "{0} · child {1}"),
				FText::FromName(lParent->GetFName()), FText::AsNumber(aIndices.FindRef(&aWidget)));
		}
		return LOCTEXT("RootWidget", "Root");
	}

	FText GetClassLabel(const UClass * aClass)
	{
		return aClass ? aClass->GetDisplayNameText() : LOCTEXT("NoClass", "None");
	}

	FString DescribeInterfaces(const UBlueprint * aBlueprint)
	{
		TArray<FString> lInterfaces;
		for (const FBPInterfaceDescription & lInterface : aBlueprint->ImplementedInterfaces)
		{
			if (lInterface.Interface)
				lInterfaces.Add(lInterface.Interface->GetPathName());
		}
		lInterfaces.Sort();
		return FString::Join(lInterfaces, TEXT("\n"));
	}
}

const TArray<FBlueprintNodeDifference> & BlueprintDiffModel::GetGraphDifferences(
	const FBlueprintGraphPair & aPair, FBlueprintGraphDiffs & aDiffs)
{
	if (const TArray<FBlueprintNodeDifference> * const lCached = aDiffs.ByGraphPair.Find(aPair))
		return *lCached;

	TArray<FBlueprintNodeDifference> & lDifferences = aDiffs.ByGraphPair.Add(aPair);
	TArray<FDiffSingleResult> lResults;
	FGraphDiffControl::DiffGraphs(aPair.Revision.Get(), aPair.Working.Get(), lResults);
	RepairReorderedPinDifferences(aPair, aDiffs.RevisionSourcePackage, lResults);
	TMap<int32, FBlueprintGraphRevertTarget> lRevertTargets;
	AddFunctionDifferences(aPair, lResults, lRevertTargets);
	TArray<FHistoricTextFormatData> lFormatData;
	for (int32 lIndex = 0; lIndex < lResults.Num(); ++lIndex)
	{
		FDiffSingleResult & lResult = lResults[lIndex];
		if (!lResult.IsRealDifference() || IsEquivalentPinDefaultChange(lResult, aDiffs.RevisionSourcePackage))
			continue;

		const FBlueprintLocalVariableTarget lLocalVariable = DescribeLocalVariableDiff(lResult, lFormatData);
		if (IsEquivalentLocalVariableTypeChange(lResult, lLocalVariable, aDiffs.RevisionSourcePackage))
			continue;

		UEdGraphNode * const lFirst = lResult.Pin1 ? lResult.Pin1->GetOwningNode() : lResult.Node1;
		UEdGraphNode * const lSecond = lResult.Pin2 ? lResult.Pin2->GetOwningNode() : lResult.Node2;
		const auto lFindOwner = [lFirst, lSecond](const UEdGraph * aGraph) -> UEdGraphNode *
		{
			for (UEdGraphNode * lNode : { lFirst, lSecond })
			{
				if (lNode && lNode->GetGraph() == aGraph && lNode->NodeGuid.IsValid())
					return lNode;
			}
			return nullptr;
		};
		const FBlueprintGraphRevertTarget * const lExplicitTarget = lRevertTargets.Find(lIndex);
		const FBlueprintGraphRevertTarget lRevert = lExplicitTarget ? *lExplicitTarget : DescribeGraphRevert(lResult, lFormatData);
		lResult.Node1 = nullptr;
		lResult.Node2 = nullptr;
		lResult.Pin1 = nullptr;
		lResult.Pin2 = nullptr;
		lResult.Object1 = nullptr;
		lResult.Object2 = nullptr;
		lDifferences.Add({ lFindOwner(aPair.Revision.Get()), lFindOwner(aPair.Working.Get()), MoveTemp(lResult),
			lLocalVariable, lRevert });
	}
	AddLocalVariableCaseChanges(aPair, lDifferences);
	return lDifferences;
}

TArray<FBlueprintGraphChange> BlueprintDiffModel::FindChangedGraphs(const UBlueprint * aRevision,
	const UBlueprint * aWorking, FBlueprintGraphDiffs * aCachedDiffs)
{
	TArray<FBlueprintGraphChange> lChanges;
	for (const FBlueprintGraphPair & lPair : PairGraphs(GetComparedGraphs(aRevision), GetComparedGraphs(aWorking), aRevision, aWorking))
	{
		FBlueprintGraphChange lChange;
		lChange.Root = lPair;
		lChange.HasRootChanges = HasGraphChanges(lPair, aCachedDiffs);
		const UEdGraph * const lRevisionGraph = lPair.Revision.Get();
		const UEdGraph * const lWorkingGraph = lPair.Working.Get();
		if (lRevisionGraph && lWorkingGraph)
		{
			const auto lGetAuthoredChildren = [](const UEdGraph & aGraph)
			{
				TArray<UEdGraph *> lChildren;
				aGraph.GetAllChildrenGraphs(lChildren);
				// The native node diff compares the formula and external pins on the owner.
				// Its generated graph has transient node and pin identities after reconstruction.
				lChildren.RemoveAll([](const UEdGraph * aChild)
				{
					const auto * const lOwner = Cast<UK2Node_MathExpression>(aChild->GetOuter());
					return lOwner && lOwner->BoundGraph == aChild;
				});
				return lChildren;
			};
			const auto lRevisionChildren = lGetAuthoredChildren(*lRevisionGraph);
			const auto lWorkingChildren = lGetAuthoredChildren(*lWorkingGraph);
			for (const FBlueprintGraphPair & lChild : PairGraphs(lRevisionChildren, lWorkingChildren, lRevisionGraph, lWorkingGraph))
			{
				if (HasGraphChanges(lChild, aCachedDiffs))
					lChange.ChangedChildren.Add(lChild);
			}
		}
		if (lChange.HasRootChanges || !lChange.ChangedChildren.IsEmpty())
			lChanges.Add(MoveTemp(lChange));
	}
	return lChanges;
}

TArray<FBlueprintSettingChange> BlueprintDiffModel::FindChangedProperties(const UObject & aRevision, const UObject & aWorking,
	const FText & aLabel)
{
	TArray<FBlueprintSettingChange> lChanges;
	AddPropertyChanges(lChanges, aLabel, aRevision.GetClass(), &aRevision, aRevision.GetPackage(),
		aWorking.GetClass(), &aWorking, aWorking.GetPackage());
	return lChanges;
}

TArray<FBlueprintWidgetChange> BlueprintDiffModel::FindChangedWidgets(
	const UWidgetBlueprint * aRevision, const UWidgetBlueprint * aWorking)
{
	TArray<FBlueprintWidgetChange> lChanges;
	const UWidgetTree * const lOldTree = aRevision->WidgetTree;
	const UWidgetTree * const lWorkingTree = aWorking->WidgetTree;
	if (!lOldTree || !lWorkingTree)
		return lChanges;

	TArray<UWidget *> lOldWidgets;
	TArray<UWidget *> lWorkingWidgets;
	lOldTree->GetAllWidgets(lOldWidgets);
	lWorkingTree->GetAllWidgets(lWorkingWidgets);
	const auto lOldNamedSlots = DescribeNamedSlots(*lOldTree, lOldWidgets);
	const auto lWorkingNamedSlots = DescribeNamedSlots(*lWorkingTree, lWorkingWidgets);
	const auto lOldIndices = IndexPanelChildren(lOldWidgets);
	const auto lWorkingIndices = IndexPanelChildren(lWorkingWidgets);

	TMap<FName, UWidget *> lWorkingByName;
	TMap<FGuid, UWidget *> lWorkingByGuid;
	for (UWidget * const lWidget : lWorkingWidgets)
	{
		const FName lName = lWidget->GetFName();
		lWorkingByName.Add(lName, lWidget);
		if (const FGuid * const lGuid = aWorking->WidgetVariableNameToGuidMap.Find(lName); lGuid && lGuid->IsValid())
			lWorkingByGuid.Add(*lGuid, lWidget);
	}

	// Reserve GUID matches before using names, so a new widget cannot steal a renamed widget's match.
	TMap<const UWidget *, UWidget *> lMatches;
	TSet<const UWidget *> lMatchedWorking;
	for (const UWidget * const lWidget : lOldWidgets)
	{
		if (const FGuid * const lGuid = aRevision->WidgetVariableNameToGuidMap.Find(lWidget->GetFName()))
		{
			if (UWidget * const lMatch = lWorkingByGuid.FindRef(*lGuid); lMatch && !lMatchedWorking.Contains(lMatch))
			{
				lMatches.Add(lWidget, lMatch);
				lMatchedWorking.Add(lMatch);
			}
		}
	}
	for (const UWidget * const lWidget : lOldWidgets)
	{
		if (!lMatches.Contains(lWidget))
		{
			if (UWidget * const lMatch = lWorkingByName.FindRef(lWidget->GetFName()); lMatch && !lMatchedWorking.Contains(lMatch))
			{
				lMatches.Add(lWidget, lMatch);
				lMatchedWorking.Add(lMatch);
			}
		}
	}

	const FText lMissing = LOCTEXT("WidgetAbsent", "Not present");
	for (const UWidget * const lOld : lOldWidgets)
	{
		const UWidget * const lWorking = lMatches.FindRef(lOld);
		const FText lOldName = FText::FromName(lOld->GetFName());
		if (!lWorking)
		{
			lChanges.Add({ { FText::Format(LOCTEXT("RemovedWidget", "{0} (removed)"), lOldName),
				DescribeWidgetPosition(*lOld, lOldNamedSlots, lOldIndices), lMissing, {}, true }, NAME_None });
			continue;
		}

		const FName lWorkingName = lWorking->GetFName();
		const FText lWidgetLabel = FText::FromName(lWorkingName);
		if (lOld->GetFName() != lWorkingName)
		{
			lChanges.Add({ { FText::Format(LOCTEXT("RenamedWidget", "{0} → {1}"), lOldName, lWidgetLabel),
				lOldName, lWidgetLabel }, lWorkingName });
		}
		const FText lOldPosition = DescribeWidgetPosition(*lOld, lOldNamedSlots, lOldIndices);
		const FText lWorkingPosition = DescribeWidgetPosition(*lWorking, lWorkingNamedSlots, lWorkingIndices);
		if (!lOldPosition.EqualTo(lWorkingPosition))
		{
			lChanges.Add({ { FText::Format(LOCTEXT("MovedWidget", "{0} · hierarchy"), lWidgetLabel),
				lOldPosition, lWorkingPosition }, lWorkingName });
		}

		TArray<FBlueprintSettingChange> lProperties;
		if (lOld->GetClass() == lWorking->GetClass())
		{
			AddPropertyChanges(lProperties, lWidgetLabel, lOld->GetClass(), lOld, lOldTree,
				lWorking->GetClass(), lWorking, lWorkingTree);
		}
		else
		{
			lChanges.Add({ { FText::Format(LOCTEXT("WidgetType", "{0} · widget type"), lWidgetLabel),
				GetClassLabel(lOld->GetClass()), GetClassLabel(lWorking->GetClass()) }, lWorkingName });
		}

		const UPanelSlot * const lOldSlot = lOld->Slot;
		const UPanelSlot * const lWorkingSlot = lWorking->Slot;
		if (lOldSlot && lWorkingSlot)
		{
			AddPropertyChanges(lProperties, FText::Format(LOCTEXT("WidgetSlot", "{0} · slot"), lWidgetLabel),
				lOldSlot->GetClass(), lOldSlot, lOldTree, lWorkingSlot->GetClass(), lWorkingSlot, lWorkingTree);
		}
		for (FBlueprintSettingChange & lProperty : lProperties)
			lChanges.Add({ MoveTemp(lProperty), lWorkingName });
	}
	for (const UWidget * const lWorking : lWorkingWidgets)
	{
		if (!lMatchedWorking.Contains(lWorking))
		{
			lChanges.Add({ { FText::Format(LOCTEXT("AddedWidget", "{0} (added)"), FText::FromName(lWorking->GetFName())),
				lMissing, DescribeWidgetPosition(*lWorking, lWorkingNamedSlots, lWorkingIndices) }, lWorking->GetFName() });
		}
	}

	lChanges.Sort([](const FBlueprintWidgetChange & aLeft, const FBlueprintWidgetChange & aRight)
	{
		return aLeft.Values.Label.CompareTo(aRight.Values.Label) < 0;
	});
	return lChanges;
}

TArray<FBlueprintSettingChange> BlueprintDiffModel::FindChangedSettings(const UBlueprint * aRevision, const UBlueprint * aWorking,
	FName aRevisionSourcePackage)
{
	TArray<FBlueprintSettingChange> lChanges;
	if (aRevision->ParentClass != aWorking->ParentClass)
		lChanges.Add({ LOCTEXT("ParentClass", "Parent class"), GetClassLabel(aRevision->ParentClass), GetClassLabel(aWorking->ParentClass) });

	const FString lRevisionInterfaces = DescribeInterfaces(aRevision);
	const FString lWorkingInterfaces = DescribeInterfaces(aWorking);
	if (lRevisionInterfaces != lWorkingInterfaces)
	{
		lChanges.Add({ LOCTEXT("Interfaces", "Implemented interfaces"),
			lRevisionInterfaces.IsEmpty() ? LOCTEXT("NoInterfaces", "None") : FText::FromString(lRevisionInterfaces),
			lWorkingInterfaces.IsEmpty() ? LOCTEXT("NoInterfaces", "None") : FText::FromString(lWorkingInterfaces) });
	}

	AddPropertyChanges(lChanges, LOCTEXT("ClassSettings", "Class Settings"), aRevision->GetClass(), aRevision,
		aRevision->GetPackage(), aWorking->GetClass(), aWorking, aWorking->GetPackage(), { EBlueprintSettingKind::ClassSetting });

	const UObject * const lRevisionDefaults = DiffUtils::GetCDO(aRevision);
	const UObject * const lWorkingDefaults = DiffUtils::GetCDO(aWorking);
	if (lRevisionDefaults && lWorkingDefaults)
	{
		AddPropertyChanges(lChanges, LOCTEXT("ClassDefaults", "Class Defaults"), lRevisionDefaults->GetClass(), lRevisionDefaults,
			aRevision->GetPackage(), lWorkingDefaults->GetClass(), lWorkingDefaults, aWorking->GetPackage(), { EBlueprintSettingKind::ClassDefault });
		for (FBlueprintSettingChange & lChange : lChanges)
		{
			if (lChange.Target.Kind == EBlueprintSettingKind::ClassDefault)
			{
				lChange.Target.Member = lChange.Target.Property;
				lChange.Target.IsDispatcher = FindDispatcherSignature(aWorking, lChange.Target.Member)
					|| FindDispatcherSignature(aRevision, lChange.Target.Member);
			}
		}
	}

	TSet<FName> lOldVariableNames;
	TSet<FName> lRemovedMembers;
	TMap<FName, const FBPVariableDescription *> lWorkingVariables;
	for (const FBPVariableDescription & lVariable : aWorking->NewVariables)
	{
		if (!lWorkingVariables.Contains(lVariable.VarName))
			lWorkingVariables.Add(lVariable.VarName, &lVariable);
	}
	const UStruct * const lVariableType = FBPVariableDescription::StaticStruct();
	for (const FBPVariableDescription & lVariable : aRevision->NewVariables)
	{
		lOldVariableNames.Add(lVariable.VarName);
		const FBPVariableDescription * const lWorkingVariable = lWorkingVariables.FindRef(lVariable.VarName);
		UEdGraph * const lOldSignature = FindDispatcherSignature(aRevision, lVariable.VarName);
		UEdGraph * const lNewSignature = FindDispatcherSignature(aWorking, lVariable.VarName);
		if (!lWorkingVariable)
		{
			lRemovedMembers.Add(lVariable.VarName);
			const FText lLabel = lOldSignature ? LOCTEXT("RemovedDispatcher", "Removed event dispatcher {0}") : LOCTEXT("RemovedVariable", "Removed variable {0}");
			lChanges.Add({ FText::Format(lLabel, FText::FromName(lVariable.VarName)),
				lOldSignature ? DescribeDispatcher(lOldSignature) : FText::FromName(lVariable.VarName), LOCTEXT("MissingValue", "Not present"),
				{ EBlueprintSettingKind::Member, lVariable.VarName, NAME_None, lOldSignature != nullptr }, true });
		}
		else
		{
			AddPropertyChanges(lChanges, FText::FromName(lVariable.VarName), lVariableType, &lVariable, aRevision->GetPackage(),
				lVariableType, lWorkingVariable, aWorking->GetPackage(),
				{ EBlueprintSettingKind::MemberProperty, lVariable.VarName, NAME_None, lNewSignature != nullptr });
			AddMemberTypeChange(lChanges, lVariable, *lWorkingVariable,
				*aRevision->GetOutermost(), aRevisionSourcePackage, lNewSignature != nullptr);
			AddMemberDescriptionChanges(lChanges, lVariable, *lWorkingVariable, lNewSignature != nullptr);
			if (lOldSignature && lNewSignature && HasDispatcherChanges(*lOldSignature, *lNewSignature, aRevisionSourcePackage))
			{
				FText lBefore = DescribeDispatcher(lOldSignature);
				FText lAfter = DescribeDispatcher(lNewSignature);
				if (lBefore.EqualTo(lAfter))
				{
					lBefore = DescribeDispatcher(lOldSignature, true, aRevisionSourcePackage);
					lAfter = DescribeDispatcher(lNewSignature, true);
				}
				lChanges.Add({ FText::Format(LOCTEXT("DispatcherSignature", "Event dispatcher · {0}"), FText::FromName(lVariable.VarName)),
					MoveTemp(lBefore), MoveTemp(lAfter),
					{ EBlueprintSettingKind::DispatcherSignature, lVariable.VarName, NAME_None, true } });
			}
		}
	}
	for (const FBPVariableDescription & lVariable : aWorking->NewVariables)
	{
		if (!lOldVariableNames.Contains(lVariable.VarName))
		{
			const UEdGraph * const lSignature = FindDispatcherSignature(aWorking, lVariable.VarName);
			const FText lLabel = lSignature ? LOCTEXT("AddedDispatcher", "Added event dispatcher {0}") : LOCTEXT("AddedVariable", "Added variable {0}");
			lChanges.Add({ FText::Format(lLabel, FText::FromName(lVariable.VarName)),
				LOCTEXT("MissingValue", "Not present"), lSignature ? DescribeDispatcher(lSignature) : FText::FromName(lVariable.VarName),
				{ EBlueprintSettingKind::Member, lVariable.VarName, NAME_None, lSignature != nullptr } });
		}
	}

	if (lWorkingDefaults && !lRemovedMembers.IsEmpty())
	{
		const UClass * const lWorkingClass = lWorkingDefaults->GetClass();
		lChanges.RemoveAll([&](const FBlueprintSettingChange & aChange)
		{
			if (aChange.Target.Kind != EBlueprintSettingKind::ClassDefault || !lRemovedMembers.Contains(aChange.Target.Member))
				return false;

			// A member removal includes its default. Keep a separate row for an inherited property of the same name.
			const FProperty * const lProperty = FindFProperty<FProperty>(lWorkingClass, aChange.Target.Member);
			return !lProperty || lProperty->GetOwnerStruct() == lWorkingClass;
		});
	}
	return lChanges;
}

UEdGraph * BlueprintDiffModel::FindDispatcherSignature(const UBlueprint * aBlueprint, FName aMember)
{
	const auto * lGraph = aBlueprint->DelegateSignatureGraphs.FindByPredicate([aMember](const UEdGraph * aGraph)
	{
		return aGraph && aGraph->GetFName() == aMember;
	});
	return lGraph ? lGraph->Get() : nullptr;
}

#undef LOCTEXT_NAMESPACE
