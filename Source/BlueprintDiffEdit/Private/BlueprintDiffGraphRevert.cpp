#include "BlueprintDiffModel.h"

#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraphNode_Comment.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "K2Node_CallFunction.h"
#include "K2Node_EditablePinBase.h"
#include "K2Node_ExecutionSequence.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_IfThenElse.h"
#include "K2Node_Knot.h"
#include "K2Node_MathExpression.h"
#include "K2Node_Variable.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "ScopedTransaction.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "BlueprintDiffGraphRevert"

namespace
{
	UEdGraphNode * FindGraphNode(const UEdGraph & aGraph, const FGuid & aGuid)
	{
		if (!aGuid.IsValid())
			return nullptr;
		UEdGraphNode * lMatch = nullptr;
		for (UEdGraphNode * const lNode : aGraph.Nodes)
		{
			if (lNode && lNode->NodeGuid == aGuid)
			{
				if (lMatch)
					return nullptr;
				lMatch = lNode;
			}
		}
		return lMatch;
	}

	bool ReportGraphIssue(FText & aError, TArray<FBlueprintRevertIssue> & aIssues, UEdGraphNode * aNode, const FText & aAction)
	{
		if (!aNode)
			aError = aAction;
		else
		{
			const UEdGraph * const lGraph = aNode->GetGraph();
			aIssues.Add({ aNode, FText::Format(LOCTEXT("GraphIssue", "{0} / {1} ({2}, {3})\n{4}"),
				FText::FromString(lGraph->GetPathName(lGraph->GetTypedOuter<UBlueprint>())),
				aNode->GetNodeTitle(ENodeTitleType::ListView), FText::AsNumber(aNode->NodePosX),
				FText::AsNumber(aNode->NodePosY), aAction) });
		}
		return false;
	}

	bool SamePinRole(const UEdGraphPin & aFirst, const UEdGraphPin & aSecond)
	{
		const UEdGraphPin * lFirst = &aFirst;
		const UEdGraphPin * lSecond = &aSecond;
		while (lFirst && lSecond)
		{
			if (lFirst->PinName != lSecond->PinName || lFirst->Direction != lSecond->Direction
				|| lFirst->bOrphanedPin || lSecond->bOrphanedPin)
				return false;
			lFirst = lFirst->ParentPin;
			lSecond = lSecond->ParentPin;
		}
		return !lFirst && !lSecond;
	}

	UEdGraphPin * FindWorkingPeer(const UEdGraphPin & aRevisionPin, const UEdGraph & aWorking)
	{
		const UEdGraphNode * const lRevisionNode = aRevisionPin.GetOwningNodeUnchecked();
		UEdGraphNode * const lWorkingNode = lRevisionNode ? FindGraphNode(aWorking, lRevisionNode->NodeGuid) : nullptr;
		if (!lWorkingNode || lWorkingNode->GetClass() != lRevisionNode->GetClass())
			return nullptr;
		if (UEdGraphPin * const lExact = lWorkingNode->FindPinById(aRevisionPin.PinId);
			lExact && SamePinRole(aRevisionPin, *lExact))
			return lExact;
		UEdGraphPin * lMatch = nullptr;
		for (UEdGraphPin * const lPin : lWorkingNode->Pins)
		{
			if (lPin && SamePinRole(aRevisionPin, *lPin))
			{
				if (lMatch)
					return nullptr;
				lMatch = lPin;
			}
		}
		return lMatch;
	}

	bool RevertWire(UEdGraph & aGraph, UEdGraphPin & aOld, UEdGraphPin & aWorking, EDiffType::Type aKind,
		FText & aError, TArray<FBlueprintRevertIssue> & aIssues)
	{
		TSet<UEdGraphPin *> lRetained;
		TArray<UEdGraphPin *> lMissing;
		for (const UEdGraphPin * const lHistoricalPeer : aOld.LinkedTo)
		{
			UEdGraphPin * const lPeer = lHistoricalPeer ? FindWorkingPeer(*lHistoricalPeer, aGraph) : nullptr;
			if (lPeer && aWorking.LinkedTo.Contains(lPeer))
				lRetained.Add(lPeer);
			else
				lMissing.Add(lPeer);
		}
		TArray<UEdGraphPin *> lAdded;
		for (UEdGraphPin * const lPeer : aWorking.LinkedTo)
		{
			if (!lRetained.Contains(lPeer))
				lAdded.Add(lPeer);
		}
		const bool lRemove = aKind != EDiffType::PIN_LINKEDTO_NUM_DEC;
		const bool lRestore = aKind != EDiffType::PIN_LINKEDTO_NUM_INC;
		if ((lRemove && lAdded.Num() != 1) || (lRestore && lMissing.Num() != 1))
		{
			return ReportGraphIssue(aError, aIssues, aWorking.GetOwningNode(), FText::Format(LOCTEXT("MultipleWires",
				"Pin {0} has several changed connections. Restore one connection manually to isolate the change, then retry."),
				FText::FromName(aWorking.PinName)));
		}
		UEdGraphPin * const lDrop = lRemove ? lAdded[0] : nullptr;
		UEdGraphPin * const lWant = lRestore ? lMissing[0] : nullptr;
		const auto lValidPeer = [&](const UEdGraphPin * aPeer)
		{
			const UEdGraphNode * const lOwner = aPeer ? aPeer->GetOwningNodeUnchecked() : nullptr;
			return lOwner && !aPeer->IsPendingKill() && lOwner->GetGraph() == &aGraph && aPeer->Direction != aWorking.Direction;
		};
		if ((lRemove && !lValidPeer(lDrop)) || (lRestore && !lValidPeer(lWant)))
		{
			return ReportGraphIssue(aError, aIssues, aWorking.GetOwningNode(), FText::Format(LOCTEXT("MissingPeer",
				"Pin {0} refers to an unavailable endpoint. Restore the other node and pin before retrying."),
				FText::FromName(aWorking.PinName)));
		}
		if (lWant)
		{
			const FPinConnectionResponse lResponse = aGraph.GetSchema()->CanCreateConnection(&aWorking, lWant);
			const bool lOnlyReplacingSelected = lResponse.Response == CONNECT_RESPONSE_BREAK_OTHERS_A
				&& lDrop && aWorking.LinkedTo.Num() == 1;
			if (lResponse.Response != CONNECT_RESPONSE_MAKE && !lOnlyReplacingSelected)
			{
				return ReportGraphIssue(aError, aIssues, lWant->GetOwningNode(), FText::Format(LOCTEXT("WireConflict",
					"Cannot reconnect pin {0} independently. Free that pin or add a compatible conversion before retrying. {1}"),
					FText::FromName(lWant->PinName), lResponse.Message));
			}
		}

		const FScopedTransaction lTransaction(LOCTEXT("RevertWire", "Revert Blueprint connection"));
		aGraph.Modify();
		TArray<FEdGraphPinReference> lChangedPins { FEdGraphPinReference(&aWorking) };
		if (lDrop)
		{
			lChangedPins.Emplace(lDrop);
			aWorking.BreakLinkTo(lDrop);
		}
		if (lWant)
		{
			lChangedPins.Emplace(lWant);
			aWorking.MakeLinkTo(lWant);
		}
		for (const FEdGraphPinReference & lRef : lChangedPins)
		{
			if (UEdGraphPin * const lPin = lRef.Get())
				lPin->GetOwningNode()->PinConnectionListChanged(lPin);
		}
		return true;
	}

	bool IsIndependentNode(const UEdGraphNode & aNode)
	{
		const UClass * const lClass = aNode.GetClass();
		return lClass == UEdGraphNode_Comment::StaticClass() || lClass == UK2Node_Knot::StaticClass()
			|| lClass == UK2Node_ExecutionSequence::StaticClass() || lClass == UK2Node_IfThenElse::StaticClass();
	}

	bool HasWires(const UEdGraphNode & aNode)
	{
		return aNode.Pins.ContainsByPredicate([](const UEdGraphPin * aPin) { return !aPin || aPin->HasAnyConnections(); });
	}

	bool CanCopyPinData(const UEdGraphPin & aPin, const UPackage & aHistoricalPackage)
	{
		const UObject * const lObjects[] { aPin.DefaultObject, aPin.PinType.PinSubCategoryObject.Get(),
			aPin.PinType.PinValueType.TerminalSubCategoryObject.Get() };
		for (const UObject * const lObject : lObjects)
		{
			if (lObject && lObject->GetOutermost() == &aHistoricalPackage)
				return false;
		}
		return !aPin.GetDefaultAsString().Contains(aHistoricalPackage.GetName(), ESearchCase::CaseSensitive);
	}

	bool HasMatchingMathInterface(const UK2Node_MathExpression & aOld, const UK2Node_MathExpression & aWorking)
	{
		if (aOld.Pins.Num() != aWorking.Pins.Num())
			return false;
		for (const UEdGraphPin * const lPin : aOld.Pins)
		{
			if (!lPin || lPin->ParentPin || !lPin->SubPins.IsEmpty())
				return false;
			const UEdGraphPin * const lWorkingPin = aWorking.FindPin(lPin->PinName, lPin->Direction);
			if (!lWorkingPin || lWorkingPin->PinType != lPin->PinType || !lWorkingPin->SubPins.IsEmpty()
				|| !SamePinRole(*lPin, *lWorkingPin))
				return false;
		}
		return true;
	}

	int32 AccessRank(uint32 aFlags)
	{
		if (aFlags & FUNC_Private)
			return 0;
		return aFlags & FUNC_Protected ? 1 : 2;
	}
}

bool BlueprintDiffModel::RevertGraphChange(UBlueprint * aWorking, const UBlueprint * aRevision, const FBlueprintGraphPair & aGraphs,
	const FGuid & aRevisionNode, const FGuid & aWorkingNode, const FBlueprintGraphRevertTarget & aTarget,
	FText & aError, TArray<FBlueprintRevertIssue> & aIssues)
{
	aError = FText::GetEmpty();
	aIssues.Reset();
	UEdGraph * const lGraph = aGraphs.Working.Get();
	const UEdGraph * const lRevisionGraph = aGraphs.Revision.Get();
	if (!aWorking || !aRevision || aWorking == aRevision || !lGraph || !lRevisionGraph || !lGraph->bEditable
		|| FBlueprintEditorUtils::FindBlueprintForGraph(lGraph) != aWorking
		|| FBlueprintEditorUtils::FindBlueprintForGraph(lRevisionGraph) != aRevision)
	{
		aError = LOCTEXT("GraphUnavailable", "The compared graphs are unavailable or read-only. Reopen the comparison before retrying.");
		return false;
	}
	const auto * const lSchema = Cast<UEdGraphSchema_K2>(lGraph->GetSchema());
	if (!lSchema || lGraph->Schema != lRevisionGraph->Schema)
		return false;

	UEdGraphNode * const lOld = FindGraphNode(*lRevisionGraph, aRevisionNode);
	UEdGraphNode * const lNode = FindGraphNode(*lGraph, aWorkingNode);
	const UPackage & lRevisionPackage = *aRevision->GetOutermost();
	using EKind = EBlueprintGraphRevertKind;
	if (aTarget.Kind == EKind::AddedNode)
	{
		if (!lNode || FindGraphNode(*lRevisionGraph, aWorkingNode))
			return false;
		const UClass * const lClass = lNode->GetClass();
		const bool lSafeRemoval = IsIndependentNode(*lNode) || lClass == UK2Node_CallFunction::StaticClass()
			|| lClass == UK2Node_VariableGet::StaticClass() || lClass == UK2Node_VariableSet::StaticClass();
		if (!lSafeRemoval || HasWires(*lNode))
		{
			return ReportGraphIssue(aError, aIssues, lNode, LOCTEXT("AddedNodeConnected",
				"Disconnect this node and retry if it is independent. For a node that creates a Blueprint member or owns a graph, use the native editor removal action."));
		}
		const FScopedTransaction lTransaction(LOCTEXT("RevertAddedNode", "Remove added Blueprint node"));
		aWorking->Modify();
		lGraph->Modify();
		lNode->Modify();
		FBlueprintEditorUtils::RemoveNode(aWorking, lNode);
		return true;
	}
	if (aTarget.Kind == EKind::RemovedNode)
	{
		if (!lOld || FindGraphNode(*lGraph, aRevisionNode))
			return false;
		if (!IsIndependentNode(*lOld) || HasWires(*lOld) || lOld->Pins.ContainsByPredicate([&](const UEdGraphPin * aPin)
			{ return !CanCopyPinData(*aPin, lRevisionPackage); }))
		{
			aError = LOCTEXT("RemovedNodeDependencies", "This deleted node has connections or asset dependencies. Restore the required nodes and references in the working graph, or revert the whole function.");
			return false;
		}
		const FScopedTransaction lTransaction(LOCTEXT("RestoreNode", "Restore removed Blueprint node"));
		aWorking->Modify();
		lGraph->Modify();
		UEdGraphNode * const lRestored = DuplicateObject<UEdGraphNode>(lOld, lGraph, MakeUniqueObjectName(lGraph, lOld->GetClass(), lOld->GetFName()));
		lRestored->SetFlags(RF_Transactional);
		lRestored->NodeGuid = aRevisionNode;
		lGraph->AddNode(lRestored, false, false);
		FBlueprintEditorUtils::MarkBlueprintAsModified(aWorking);
		return true;
	}
	if (!lOld || !lNode || lOld->GetClass() != lNode->GetClass() || aRevisionNode != aWorkingNode)
		return ReportGraphIssue(aError, aIssues, lNode, LOCTEXT("NodeIdentity", "The two revisions no longer identify the same node. Reopen the comparison and check whether the node was replaced."));

	if (aTarget.Kind == EKind::Position || aTarget.Kind == EKind::Comment)
	{
		const bool lPosition = aTarget.Kind == EKind::Position;
		const FScopedTransaction lTransaction(lPosition ? LOCTEXT("RestorePosition", "Restore Blueprint node position")
			: LOCTEXT("RestoreComment", "Restore Blueprint node comment"));
		lNode->Modify();
		if (lPosition)
		{
			lNode->NodePosX = lOld->NodePosX;
			lNode->NodePosY = lOld->NodePosY;
		}
		else
			lNode->NodeComment = lOld->NodeComment;
		lGraph->NotifyGraphChanged();
		return true;
	}
	if (aTarget.Kind == EKind::PinDefault || aTarget.Kind == EKind::Link)
	{
		UEdGraphPin * const lOldPin = lOld->FindPinById(aTarget.RevisionPin);
		UEdGraphPin * const lNewPin = lNode->FindPinById(aTarget.WorkingPin);
		if (!lOldPin || !lNewPin || !SamePinRole(*lOldPin, *lNewPin))
			return ReportGraphIssue(aError, aIssues, lNode, LOCTEXT("PinIdentity", "Refresh the comparison. The selected pins no longer match between revisions."));
		if (aTarget.Kind == EKind::Link)
		{
			if (!RevertWire(*lGraph, *lOldPin, *lNewPin, aTarget.LinkKind, aError, aIssues))
				return false;
		}
		else
		{
			const FString lValidation = lSchema->IsPinDefaultValid(lNewPin, lOldPin->DefaultValue,
				lOldPin->DefaultObject, lOldPin->DefaultTextValue);
			if (lNewPin->Direction != EGPD_Input || lNewPin->HasAnyConnections() || lNewPin->PinType != lOldPin->PinType
				|| !CanCopyPinData(*lOldPin, lRevisionPackage) || !lValidation.IsEmpty())
			{
				return ReportGraphIssue(aError, aIssues, lNode, FText::Format(LOCTEXT("DefaultConflict",
					"Cannot restore the default for pin {0}. Restore its type or referenced object and disconnect existing links before retrying. {1}"),
					FText::FromName(lNewPin->PinName), FText::FromString(lValidation)));
			}
			const FScopedTransaction lTransaction(LOCTEXT("RestorePinDefault", "Restore Blueprint pin default"));
			aWorking->Modify();
			lNewPin->Modify();
			lNewPin->DefaultValue = lOldPin->DefaultValue;
			lNewPin->DefaultObject = lOldPin->DefaultObject;
			lNewPin->DefaultTextValue = lOldPin->DefaultTextValue;
			lNode->PinDefaultValueChanged(lNewPin);
			FBlueprintEditorUtils::MarkBlueprintAsModified(aWorking);
			return true;
		}
		FBlueprintEditorUtils::MarkBlueprintAsModified(aWorking);
		return true;
	}
	if (aTarget.Kind == EKind::MathExpression)
	{
		const auto * const lOldMath = Cast<UK2Node_MathExpression>(lOld);
		auto * const lNewMath = Cast<UK2Node_MathExpression>(lNode);
		if (!lOldMath || !lNewMath || !lOldMath->BoundGraph || !lNewMath->BoundGraph || lOldMath->bHasCompilerMessage
			|| lOldMath->Expression.IsEmpty() || !HasMatchingMathInterface(*lOldMath, *lNewMath)
			|| lOldMath->BoundGraph->Nodes.ContainsByPredicate([](const UEdGraphNode * aNode)
			{
				if (const auto * const lCall = Cast<UK2Node_CallFunction>(aNode))
					return !lCall->GetTargetFunction() || !lCall->GetTargetFunction()->HasAnyFunctionFlags(FUNC_Native);
				return !aNode || aNode->IsA<UK2Node_Variable>();
			}))
		{
			return ReportGraphIssue(aError, aIssues, lNode, LOCTEXT("MathDependencies",
				"The formula changes the pin interface or depends on other Blueprint definitions. Restore those inputs or edit the formula in the working editor."));
		}
		const FScopedTransaction lTransaction(LOCTEXT("RestoreFormula", "Restore Math Expression formula"));
		aWorking->Modify();
		lNewMath->Modify();
		lNewMath->BoundGraph->Modify();
		for (UEdGraphNode * const lGenerated : lNewMath->BoundGraph->Nodes)
		{
			if (lGenerated)
				lGenerated->Modify();
		}
		lNewMath->OnRenameNode(lOldMath->Expression);
		return true;
	}
	if (aTarget.Kind == EKind::ParameterDefault)
	{
		const auto * const lOldEntry = Cast<UK2Node_EditablePinBase>(lOld);
		auto * const lEntry = Cast<UK2Node_EditablePinBase>(lNode);
		const auto lNamed = [&](const TSharedPtr<FUserPinInfo> & aPin) { return aPin && aPin->PinName == aTarget.Member; };
		const auto * const lOldDefault = lOldEntry ? lOldEntry->UserDefinedPins.FindByPredicate(lNamed) : nullptr;
		const auto * const lDefault = lEntry ? lEntry->UserDefinedPins.FindByPredicate(lNamed) : nullptr;
		if (!lOldDefault || !lDefault || (*lOldDefault)->PinType != (*lDefault)->PinType
			|| (*lOldDefault)->PinDefaultValue.Contains(lRevisionPackage.GetName(), ESearchCase::CaseSensitive))
		{
			return ReportGraphIssue(aError, aIssues, lNode, LOCTEXT("ParameterDefaultDependency",
				"Restore the parameter's type or referenced object before retrying this default value."));
		}
		const FScopedTransaction lTransaction(LOCTEXT("RestoreParameterDefault", "Restore Blueprint parameter default"));
		aWorking->Modify();
		lEntry->Modify();
		if (!lEntry->ModifyUserDefinedPinDefaultValue(*lDefault, (*lOldDefault)->PinDefaultValue))
			return ReportGraphIssue(aError, aIssues, lNode, LOCTEXT("ParameterDefaultRejected", "Unreal rejected this default. Open the function's Details and provide a valid value for this parameter."));
		FBlueprintEditorUtils::MarkBlueprintAsModified(aWorking);
		return true;
	}

	const auto * const lOldEntry = Cast<UK2Node_FunctionEntry>(lOld);
	auto * const lEntry = Cast<UK2Node_FunctionEntry>(lNode);
	if (!lOldEntry || !lEntry)
		return false;
	if (aTarget.Kind == EKind::FunctionFlags)
	{
		const uint32 lBefore = lOldEntry->GetExtraFlags() & aTarget.FlagMask;
		const uint32 lCurrent = lEntry->GetExtraFlags() & aTarget.FlagMask;
		if ((aTarget.FlagMask == FUNC_AccessSpecifiers && AccessRank(lBefore) < AccessRank(lCurrent))
			|| (aTarget.FlagMask == FUNC_Const && lBefore != 0)
			|| (aTarget.FlagMask == FUNC_BlueprintCallable && lBefore == 0))
		{
			return ReportGraphIssue(aError, aIssues, lEntry, LOCTEXT("FlagDependents",
				"This flag would restrict the working function. Check its callers or writes to Blueprint state, then change the flag in the function's Details."));
		}
		const FScopedTransaction lTransaction(LOCTEXT("RestoreFunctionFlag", "Restore Blueprint function flag"));
		aWorking->Modify();
		lEntry->Modify();
		lEntry->SetExtraFlags((lEntry->GetExtraFlags() & ~aTarget.FlagMask) | lBefore);
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(aWorking);
		return true;
	}
	if (aTarget.Kind == EKind::FunctionMetadata || aTarget.Kind == EKind::FunctionMetadataKey)
	{
		const FProperty * const lField = aTarget.Kind == EKind::FunctionMetadata
			? FindFProperty<FProperty>(FKismetUserDeclaredFunctionMetadata::StaticStruct(), aTarget.Member) : nullptr;
		const FString * const lPrevious = aTarget.Kind == EKind::FunctionMetadataKey
			? lOldEntry->MetaData.GetMetaDataMap().Find(aTarget.Member) : nullptr;
		if (!lField && aTarget.Kind != EKind::FunctionMetadataKey)
			return false;
		if ((lField && (aTarget.Member == GET_MEMBER_NAME_CHECKED(FKismetUserDeclaredFunctionMetadata, bThreadSafe)
			|| aTarget.Member == GET_MEMBER_NAME_CHECKED(FKismetUserDeclaredFunctionMetadata, bIsUnsafeDuringActorConstruction)))
			|| (aTarget.Kind == EKind::FunctionMetadataKey && aTarget.Member != FBlueprintMetadata::MD_FieldNotify
				&& aTarget.Member != FBlueprintMetadata::MD_FunctionCategory && aTarget.Member != FBlueprintMetadata::MD_Tooltip))
		{
			return ReportGraphIssue(aError, aIssues, lEntry, LOCTEXT("MetadataCallers", "This metadata can affect existing callers or compile rules. Restore the value through the function's Details after checking its callers."));
		}
		if (lPrevious && lPrevious->Contains(lRevisionPackage.GetName(), ESearchCase::CaseSensitive))
			return ReportGraphIssue(aError, aIssues, lEntry, LOCTEXT("MetadataDependency", "The metadata refers to a historical object. Set an equivalent value in the working function's Details."));
		const FScopedTransaction lTransaction(LOCTEXT("RestoreFunctionMetadata", "Restore Blueprint function metadata"));
		aWorking->Modify();
		lEntry->Modify();
		if (lField)
			lField->CopyCompleteValue_InContainer(&lEntry->MetaData, &lOldEntry->MetaData);
		else if (lPrevious)
			lEntry->MetaData.SetMetaData(aTarget.Member, *lPrevious);
		else
			lEntry->MetaData.RemoveMetaData(aTarget.Member);
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(aWorking);
		return true;
	}
	return false;
}

#undef LOCTEXT_NAMESPACE
