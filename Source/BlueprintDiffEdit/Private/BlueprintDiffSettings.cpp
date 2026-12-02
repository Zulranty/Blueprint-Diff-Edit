#include "BlueprintDiffModel.h"

#include "BlueprintDiffFunction.h"
#include "DiffUtils.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "K2Node.h"
#include "K2Node_CallFunction.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet/KismetMathLibrary.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "ScopedTransaction.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "BlueprintDiffSettings"

namespace
{
	FString GetRollbackValue(const FProperty & aProperty, const void * aContainer)
	{
		FString lValue;
		aProperty.ExportTextItem_Direct(lValue, aProperty.ContainerPtrToValuePtr<void>(aContainer),
			nullptr, nullptr, PPF_None);
		return lValue;
	}

	bool CanCopyProperty(const FProperty * aOld, const FProperty * aWorking,
		const void * aBefore, const UPackage & aRevisionPackage)
	{
		return aOld && aWorking && aOld->SameType(aWorking) && aOld->ArrayDim == aWorking->ArrayDim
			&& !aOld->ContainsInstancedObjectProperty() && !aOld->IsA<FDelegateProperty>()
			&& !aOld->IsA<FMulticastDelegateProperty>()
			&& !GetRollbackValue(*aOld, aBefore).Contains(aRevisionPackage.GetName(), ESearchCase::CaseSensitive);
	}

	bool RevertObjectProperty(UBlueprint & aBlueprint, const UObject & aOld, UObject & aWorking,
		FName aProperty, const UPackage & aRevisionPackage, FText & aError)
	{
		const FProperty * const lOld = FindFProperty<FProperty>(aOld.GetClass(), aProperty);
		FProperty * const lWorking = FindFProperty<FProperty>(aWorking.GetClass(), aProperty);
		if (!CanCopyProperty(lOld, lWorking, &aOld, aRevisionPackage) || !lWorking->HasAnyPropertyFlags(CPF_Edit)
			|| lWorking->HasAnyPropertyFlags(CPF_EditConst | CPF_DisableEditOnTemplate))
		{
			aError = LOCTEXT("IncompatibleProperty", "This value cannot be restored in isolation. It may be read-only, have changed type, or depend on the historical asset.");
			return false;
		}

		const FScopedTransaction lTransaction(LOCTEXT("RevertProperty", "Revert Blueprint setting to compared revision"));
		aBlueprint.Modify();
		aWorking.SetFlags(RF_Transactional);
		aWorking.Modify();
		aWorking.PreEditChange(lWorking);
		lWorking->CopyCompleteValue(lWorking->ContainerPtrToValuePtr<void>(&aWorking), lOld->ContainerPtrToValuePtr<void>(&aOld));
		const UObject * lObjects[] = { &aWorking };
		FPropertyChangedEvent lChange(lWorking, EPropertyChangeType::ValueSet, lObjects);
		aWorking.PostEditChangeProperty(lChange);
		FBlueprintEditorUtils::MarkBlueprintAsModified(&aBlueprint, lChange);
		FBlueprintEditorUtils::PostEditChangeBlueprintActors(&aBlueprint);
		return true;
	}

	bool RestoreVariable(UBlueprint & aWorking, const UBlueprint & aRevision,
		const FBPVariableDescription & aVariable, FText & aError)
	{
		const FName lName = aVariable.VarName;
		if (!FBlueprintEditorUtils::IsGraphNameUnique(&aWorking, lName)
			|| (aWorking.SkeletonGeneratedClass && FindFProperty<FProperty>(aWorking.SkeletonGeneratedClass, lName))
			|| aWorking.NewVariables.ContainsByPredicate([&aVariable](const FBPVariableDescription & aOther)
				{ return aOther.VarGuid == aVariable.VarGuid; }))
		{
			aError = LOCTEXT("MemberCollision", "The member from the selected revision conflicts with an existing Blueprint member.");
			return false;
		}

		FBPVariableDescription lRestored = aVariable;
		if (const UObject * const lDefaults = DiffUtils::GetCDO(&aRevision))
		{
			if (const FProperty * const lDefault = FindFProperty<FProperty>(lDefaults->GetClass(), lName))
				lRestored.DefaultValue = GetRollbackValue(*lDefault, lDefaults);
		}
		const UPackage * const lRevisionPackage = aRevision.GetOutermost();
		const FProperty * const lType = FindFProperty<FProperty>(FBPVariableDescription::StaticStruct(), GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType));
		if (!CanCopyProperty(lType, lType, &aVariable, *lRevisionPackage)
			|| lRestored.DefaultValue.Contains(lRevisionPackage->GetName(), ESearchCase::CaseSensitive)
			|| (!lRestored.RepNotifyFunc.IsNone()
				&& (!aWorking.SkeletonGeneratedClass || !aWorking.SkeletonGeneratedClass->FindFunctionByName(lRestored.RepNotifyFunc))))
		{
			aError = LOCTEXT("MemberDependency", "The old variable depends on a type, value, or function that could not be restored from this revision.");
			return false;
		}

		const FScopedTransaction lTransaction(LOCTEXT("RestoreVariable", "Restore Blueprint variable from compared revision"));
		aWorking.Modify();
		aWorking.NewVariables.Add(MoveTemp(lRestored));
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&aWorking);
		FKismetEditorUtilities::CompileBlueprint(&aWorking);
		return true;
	}

	void AddLocalIssue(TArray<FBlueprintRevertIssue> & aIssues, UEdGraphNode & aNode, const UEdGraphPin * aPin,
		const FText & aAction)
	{
		TArray<FText> lLocation {
			FText::FromString(aNode.GetGraph()->GetPathName(aNode.GetGraph()->GetTypedOuter<UBlueprint>())),
			aNode.GetNodeTitle(ENodeTitleType::ListView)
		};
		if (aPin)
			lLocation.Add(FText::FromName(aPin->PinName));
		aIssues.Add({ &aNode, FText::Format(LOCTEXT("LocalIssueLocation", "{0} ({1}, {2})\n{3}"),
			FText::Join(FText::FromString(TEXT(" / ")), lLocation), FText::AsNumber(aNode.NodePosX),
			FText::AsNumber(aNode.NodePosY), aAction) });
	}

	bool IsLosslessNumberWidening(const FEdGraphPinType & aFrom, const FEdGraphPinType & aTo)
	{
		if (aFrom.IsContainer() || aTo.IsContainer() || aFrom.bIsReference || aTo.bIsReference
			|| aFrom.PinSubCategoryObject.IsValid() || aTo.PinSubCategoryObject.IsValid())
			return false;

		const FName lFrom = aFrom.PinCategory;
		const FName lTo = aTo.PinCategory;
		const bool lToDouble = lTo == UEdGraphSchema_K2::PC_Real && aTo.PinSubCategory == UEdGraphSchema_K2::PC_Double;
		if (lFrom == UEdGraphSchema_K2::PC_Byte)
			return lTo == UEdGraphSchema_K2::PC_Int || lTo == UEdGraphSchema_K2::PC_Int64
				|| (lTo == UEdGraphSchema_K2::PC_Real && (lToDouble || aTo.PinSubCategory == UEdGraphSchema_K2::PC_Float));
		if (lFrom == UEdGraphSchema_K2::PC_Int)
			return lTo == UEdGraphSchema_K2::PC_Int64 || lToDouble;
		return lFrom == UEdGraphSchema_K2::PC_Real && aFrom.PinSubCategory == UEdGraphSchema_K2::PC_Float && lToDouble;
	}

	bool CanKeepLiteral(const FString & aValue, const FEdGraphPinType & aFrom, const FEdGraphPinType & aTo)
	{
		// Integer literal syntax is shared by these widening conversions. Decimal float text does not
		// necessarily preserve the original binary float when parsed as a double.
		return aValue.IsEmpty() || aFrom == aTo || (aFrom.PinCategory != UEdGraphSchema_K2::PC_Real
			&& IsLosslessNumberWidening(aFrom, aTo) && aValue.IsNumeric() && !aValue.Contains(TEXT(".")));
	}

	struct FLocalPinUpdate
	{
		UEdGraphPin * Pin = nullptr;
		bool ResetDefault = false;
	};

	struct FLocalWireConversion
	{
		UEdGraphPin * Output = nullptr;
		UEdGraphPin * Input = nullptr;
		const UFunction * Function = nullptr;
		FName FunctionInput;
		FName FunctionOutput;
	};

	bool PlanWireConversion(const UEdGraphSchema_K2 & aSchema, const FEdGraphPinType & aOutput, const FEdGraphPinType & aInput,
		UEdGraphPin * aOutputPin, UEdGraphPin * aInputPin, FLocalWireConversion & aPlan)
	{
		if (!IsLosslessNumberWidening(aOutput, aInput))
			return false;
		const auto lAutocast = aSchema.SearchForAutocastFunction(aOutput, aInput);
		if (!lAutocast || lAutocast->FunctionOwner != UKismetMathLibrary::StaticClass())
			return false;
		const UFunction * const lFunction = lAutocast->FunctionOwner->FindFunctionByName(lAutocast->TargetFunction);
		if (!lFunction || !lFunction->HasAllFunctionFlags(FUNC_Native | FUNC_Static | FUNC_BlueprintPure) || lFunction->NumParms != 2)
			return false;

		const FProperty * const lReturn = lFunction->GetReturnProperty();
		const FProperty * lArgument = nullptr;
		for (TFieldIterator<FProperty> lProperty(lFunction); lProperty; ++lProperty)
		{
			if (lProperty->HasAnyPropertyFlags(CPF_Parm) && !lProperty->HasAnyPropertyFlags(CPF_OutParm | CPF_ReturnParm))
				lArgument = *lProperty;
		}
		FEdGraphPinType lArgumentType, lReturnType;
		if (!lArgument || !lReturn || !aSchema.ConvertPropertyToPinType(lArgument, lArgumentType)
			|| !aSchema.ConvertPropertyToPinType(lReturn, lReturnType)
			|| !aSchema.ArePinTypesCompatible(aOutput, lArgumentType) || !aSchema.ArePinTypesCompatible(lReturnType, aInput))
			return false;

		aPlan = { aOutputPin, aInputPin, lFunction, lArgument->GetFName(), lReturn->GetFName() };
		return true;
	}

	void PlanLocalTypeChange(const TArray<UK2Node *> & aReferences, const FEdGraphPinType & aType, const UClass * aClass,
		TArray<FLocalPinUpdate> & aUpdates, TArray<FLocalWireConversion> & aConversions, TArray<FBlueprintRevertIssue> & aIssues)
	{
		TSet<const UEdGraphPin *> lRetyped;
		for (UK2Node * const lNode : aReferences)
		{
			const auto * const lGetter = Cast<UK2Node_VariableGet>(lNode);
			if (!(lGetter ? lGetter->IsNodePure() : lNode->IsA<UK2Node_VariableSet>()) || !Cast<UEdGraphSchema_K2>(lNode->GetSchema()))
			{
				AddLocalIssue(aIssues, *lNode, nullptr,
					LOCTEXT("LocalUnsupportedAccess", "Replace this access with a regular Get or Set and reconnect its pins before retrying."));
				continue;
			}
			for (UEdGraphPin * const lPin : lNode->Pins)
			{
				if (!lPin || lPin->IsPendingKill())
				{
					AddLocalIssue(aIssues, *lNode, nullptr, LOCTEXT("LocalMissingPin", "Refresh or recreate this node to repair its missing pin."));
					continue;
				}
				if (lPin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec || lPin->PinName == UEdGraphSchema_K2::PN_Self)
					continue;
				if (lPin->ParentPin || !lPin->SubPins.IsEmpty() || lPin->bOrphanedPin)
				{
					AddLocalIssue(aIssues, *lNode, lPin, LOCTEXT("LocalSplitPin", "Recombine this split pin or replace the orphaned pin before retrying."));
					continue;
				}

				const bool lResetDefault = lPin->DoesDefaultValueMatchAutogenerated();
				if (lPin->Direction == EGPD_Input && !lResetDefault
					&& (!CanKeepLiteral(lPin->DefaultValue, lPin->PinType, aType) || lPin->DefaultObject || !lPin->DefaultTextValue.IsEmpty()))
				{
					AddLocalIssue(aIssues, *lNode, lPin, LOCTEXT("LocalPinDefault", "Set a compatible pin value or reset the pin's default before retrying."));
					continue;
				}
				aUpdates.Add({ lPin, lResetDefault });
				lRetyped.Add(lPin);
			}
		}

		for (const FLocalPinUpdate & lUpdate : aUpdates)
		{
			UEdGraphPin * const lPin = lUpdate.Pin;
			const auto & lSchema = *CastChecked<UEdGraphSchema_K2>(lPin->GetOwningNode()->GetSchema());
			for (UEdGraphPin * const lPeer : lPin->LinkedTo)
			{
				const UEdGraphNode * const lPeerOwner = lPeer ? lPeer->GetOwningNodeUnchecked() : nullptr;
				if (!lPeerOwner || lPeer->IsPendingKill() || lPeer->Direction == lPin->Direction
					|| lPeerOwner->GetGraph() != lPin->GetOwningNode()->GetGraph())
				{
					AddLocalIssue(aIssues, *lPin->GetOwningNode(), lPin, LOCTEXT("LocalBrokenWire",
						"Repair or replace this invalid connection before retrying."));
					continue;
				}
				const bool lPeerRetyped = lRetyped.Contains(lPeer);
				if (lPeerRetyped && lPin->Direction == EGPD_Input)
					continue;

				const FEdGraphPinType & lPeerType = lPeerRetyped ? aType : lPeer->PinType;
				const bool lIsOutput = lPin->Direction == EGPD_Output;
				const FEdGraphPinType & lOutputType = lIsOutput ? aType : lPeerType;
				const FEdGraphPinType & lInputType = lIsOutput ? lPeerType : aType;
				const bool lCompatible = lSchema.ArePinTypesCompatible(lOutputType, lInputType, aClass)
					&& (!lInputType.bIsReference || lOutputType == lInputType);
				if (lCompatible)
					continue;

				FLocalWireConversion lConversion;
				if (PlanWireConversion(lSchema, lOutputType, lInputType, lIsOutput ? lPin : lPeer, lIsOutput ? lPeer : lPin, lConversion))
					aConversions.Add(lConversion);
				else
					AddLocalIssue(aIssues, *lPeer->GetOwningNode(), lPeer,
						FText::Format(LOCTEXT("LocalWireType", "The connection would need to convert {0} to {1}. Add an explicit conversion or reconnect this pin to a compatible value."),
							UEdGraphSchema_K2::TypeToText(lOutputType), UEdGraphSchema_K2::TypeToText(lInputType)));
			}
		}
	}

	void ApplyLocalTypeChange(const FEdGraphPinType & aType, const TArray<FLocalPinUpdate> & aUpdates,
		const TArray<FLocalWireConversion> & aConversions)
	{
		TSet<UEdGraph *> lChangedGraphs;
		for (const FLocalPinUpdate & lUpdate : aUpdates)
		{
			UEdGraphPin * const lPin = lUpdate.Pin;
			lPin->Modify();
			lPin->PinType = aType;
			const auto & lSchema = *CastChecked<UEdGraphSchema_K2>(lPin->GetOwningNode()->GetSchema());
			const FString lDefaultValue = lPin->DefaultValue;
			lSchema.SetPinAutogeneratedDefaultValueBasedOnType(lPin);
			if (!lUpdate.ResetDefault)
				lPin->DefaultValue = lDefaultValue;
			lChangedGraphs.Add(lPin->GetOwningNode()->GetGraph());
		}
		for (const FLocalWireConversion & lWire : aConversions)
		{
			UEdGraphNode * const lSource = lWire.Output->GetOwningNode();
			UEdGraphNode * const lTarget = lWire.Input->GetOwningNode();
			UEdGraph * const lGraph = lSource->GetGraph();
			lGraph->Modify();
			FGraphNodeCreator<UK2Node_CallFunction> lCreator(*lGraph);
			UK2Node_CallFunction * const lCast = lCreator.CreateNode();
			lCast->SetFromFunction(lWire.Function);
			lCast->NodePosX = FMath::Lerp(lSource->NodePosX, lTarget->NodePosX, 0.5f);
			lCast->NodePosY = FMath::Lerp(lSource->NodePosY, lTarget->NodePosY, 0.5f);
			lCreator.Finalize();
			lWire.Output->BreakLinkTo(lWire.Input);
			lWire.Output->MakeLinkTo(lCast->FindPinChecked(lWire.FunctionInput, EGPD_Input));
			lCast->FindPinChecked(lWire.FunctionOutput, EGPD_Output)->MakeLinkTo(lWire.Input);
		}
		for (UEdGraph * const lGraph : lChangedGraphs)
			lGraph->NotifyGraphChanged();
	}
}

bool BlueprintDiffModel::RevertSetting(UBlueprint * aWorking, const UBlueprint * aRevision,
	const FBlueprintSettingTarget & aTarget, FText & aError)
{
	aError = FText::GetEmpty();
	if (!aWorking || !aRevision || aWorking->GetClass() != aRevision->GetClass()
		|| aWorking->GetOutermost() == aRevision->GetOutermost() || aTarget.Kind == EBlueprintSettingKind::None)
		return false;

	const FName lName = aTarget.Member;
	const int32 lOldIndex = FBlueprintEditorUtils::FindNewVariableIndex(aRevision, lName);
	const int32 lNewIndex = FBlueprintEditorUtils::FindNewVariableIndex(aWorking, lName);
	const FBPVariableDescription * const lOld = lOldIndex != INDEX_NONE ? &aRevision->NewVariables[lOldIndex] : nullptr;
	FBPVariableDescription * const lNew = lNewIndex != INDEX_NONE ? &aWorking->NewVariables[lNewIndex] : nullptr;
	const bool lMemberOnlyOnOneSide = (lOld == nullptr) != (lNew == nullptr);
	const bool lRevertMember = aTarget.Kind == EBlueprintSettingKind::Member
		|| (aTarget.Kind == EBlueprintSettingKind::ClassDefault && lMemberOnlyOnOneSide);

	if (aTarget.Kind == EBlueprintSettingKind::DispatcherSignature || (aTarget.IsDispatcher && lRevertMember))
	{
		return BlueprintDiffFunction::RevertDispatcher(aWorking, aRevision,
			FindDispatcherSignature(aWorking, lName), FindDispatcherSignature(aRevision, lName), aError);
	}
	if (lRevertMember)
	{
		if (!lMemberOnlyOnOneSide)
			return false;
		if (lOld)
			return RestoreVariable(*aWorking, *aRevision, *lOld, aError);
		if (FBlueprintEditorUtils::IsVariableUsed(aWorking, lName))
		{
			aError = LOCTEXT("VariableInUse", "This added variable is still used by a Blueprint. Remove its references before reverting it.");
			return false;
		}
		const FScopedTransaction lTransaction(LOCTEXT("RemoveAddedVariable", "Revert added Blueprint variable"));
		aWorking->Modify();
		FBlueprintEditorUtils::RemoveMemberVariable(aWorking, lName);
		FKismetEditorUtilities::CompileBlueprint(aWorking);
		return true;
	}

	const UPackage & lRevisionPackage = *aRevision->GetOutermost();
	if (aTarget.Kind == EBlueprintSettingKind::ClassDefault)
	{
		const UObject * const lOldDefaults = DiffUtils::GetCDO(aRevision);
		UObject * const lNewDefaults = const_cast<UObject *>(DiffUtils::GetCDO(aWorking));
		return lOldDefaults && lNewDefaults
			&& RevertObjectProperty(*aWorking, *lOldDefaults, *lNewDefaults, aTarget.Property, lRevisionPackage, aError);
	}
	if (aTarget.Kind == EBlueprintSettingKind::ClassSetting)
		return RevertObjectProperty(*aWorking, *aRevision, *aWorking, aTarget.Property, lRevisionPackage, aError);
	if (!lOld || !lNew)
		return false;

	if (aTarget.Kind == EBlueprintSettingKind::MemberMetadata)
	{
		const bool lHasOldValue = lOld->HasMetaData(aTarget.Property);
		const FString lOldValue = lHasOldValue ? lOld->GetMetaData(aTarget.Property) : FString();
		if (lOldValue.Contains(lRevisionPackage.GetName(), ESearchCase::CaseSensitive))
		{
			aError = LOCTEXT("IncompatibleMemberMetadata", "This variable setting refers to a value in the historical package.");
			return false;
		}

		const FScopedTransaction lTransaction(LOCTEXT("RevertVariableMetadata", "Revert Blueprint variable metadata to compared revision"));
		aWorking->Modify();
		if (lHasOldValue)
			FBlueprintEditorUtils::SetBlueprintVariableMetaData(aWorking, lName, nullptr, aTarget.Property, lOldValue);
		else
			FBlueprintEditorUtils::RemoveBlueprintVariableMetaData(aWorking, lName, nullptr, aTarget.Property);
		return true;
	}

	const FProperty * const lField = FindFProperty<FProperty>(FBPVariableDescription::StaticStruct(), aTarget.Property);
	if (!CanCopyProperty(lField, lField, lOld, lRevisionPackage))
	{
		aError = LOCTEXT("IncompatibleMemberProperty", "This variable setting refers to a type or value in the historical package.");
		return false;
	}
	if (aTarget.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType))
	{
		if (aTarget.IsDispatcher || lOld->VarType.PinCategory == UEdGraphSchema_K2::PC_MCDelegate)
		{
			aError = LOCTEXT("DispatcherType", "Revert the dispatcher signature to restore its parameter types.");
			return false;
		}
		const FEdGraphPinType lType = lOld->VarType;
		FBlueprintEditorUtils::ChangeMemberVariableType(aWorking, lName, lType);
		const int32 lIndex = FBlueprintEditorUtils::FindNewVariableIndex(aWorking, lName);
		return lIndex != INDEX_NONE && aWorking->NewVariables[lIndex].VarType == lType;
	}
	if (aTarget.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, DefaultValue))
	{
		const UObject * const lOldDefaults = DiffUtils::GetCDO(aRevision);
		UObject * const lNewDefaults = const_cast<UObject *>(DiffUtils::GetCDO(aWorking));
		return lOldDefaults && lNewDefaults
			&& RevertObjectProperty(*aWorking, *lOldDefaults, *lNewDefaults, lName, lRevisionPackage, aError);
	}
	if (aTarget.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, RepNotifyFunc) && !lOld->RepNotifyFunc.IsNone()
		&& (!aWorking->SkeletonGeneratedClass || !aWorking->SkeletonGeneratedClass->FindFunctionByName(lOld->RepNotifyFunc)))
	{
		aError = LOCTEXT("MissingRepNotify", "Restore the replication callback in the working Blueprint before reverting this setting.");
		return false;
	}

	const FScopedTransaction lTransaction(LOCTEXT("RevertVariableProperty", "Revert Blueprint variable setting to compared revision"));
	aWorking->Modify();
	lField->CopyCompleteValue_InContainer(lNew, lOld);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(aWorking);
	return true;
}

bool BlueprintDiffModel::RevertLocalVariable(UBlueprint * aWorking, const UBlueprint * aRevision,
	const FBlueprintGraphPair & aGraphs, const FBlueprintLocalVariableTarget & aTarget, FText & aError,
	TArray<FBlueprintRevertIssue> & aIssues)
{
	aError = FText::GetEmpty();
	aIssues.Reset();
	UEdGraph * const lWorkingGraph = aGraphs.Working.Get();
	const UEdGraph * const lRevisionGraph = aGraphs.Revision.Get();
	if (!aTarget.CanRevert() || !BlueprintDiffFunction::IsFunction(aWorking, lWorkingGraph)
		|| !BlueprintDiffFunction::IsFunction(aRevision, lRevisionGraph)
		|| aWorking->GetOutermost() == aRevision->GetOutermost() || aWorking->GetClass() != aRevision->GetClass()
		|| lWorkingGraph->Schema != lRevisionGraph->Schema)
	{
		return false;
	}

	const auto * const lRevisionEntry = Cast<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lRevisionGraph));
	auto * const lWorkingEntry = Cast<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lWorkingGraph));
	if (!lRevisionEntry || !lWorkingEntry)
		return false;

	const auto lMatch = [&aTarget](const FBPVariableDescription & aVariable) { return aVariable.VarGuid == aTarget.Variable; };
	const FBPVariableDescription * const lOld = lRevisionEntry->LocalVariables.FindByPredicate(lMatch);
	FBPVariableDescription * const lNew = lWorkingEntry->LocalVariables.FindByPredicate(lMatch);
	const bool lRemove = aTarget.Category == EDiffType::ADDITION;
	const bool lRestore = aTarget.Category == EDiffType::SUBTRACTION;
	if ((lOld != nullptr) == lRemove || (lNew != nullptr) == lRestore)
		return false;

	const FName lFieldName = aTarget.Property;
	const bool lRename = lFieldName == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarName);
	const bool lType = lFieldName == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType);
	const UClass * const lSkeleton = aWorking->SkeletonGeneratedClass;
	const UFunction * const lScope = lSkeleton
		? lSkeleton->FindFunctionByName(lWorkingGraph->GetFName(), EIncludeSuperFlag::ExcludeSuper) : nullptr;
	if (!lScope && (lRename || lType || lRemove || lRestore))
	{
		AddLocalIssue(aIssues, *lWorkingEntry, nullptr,
			LOCTEXT("MissingLocalScope", "Compile the working Blueprint and resolve any errors in this function before retrying."));
		return false;
	}

	if (lRename && lOld->VarName == lNew->VarName)
		return false;
	if ((lRename || lRestore) && (FindFProperty<FProperty>(lScope, lOld->VarName)
		|| lWorkingEntry->LocalVariables.ContainsByPredicate([lOld](const FBPVariableDescription & aVariable)
			{ return aVariable.VarName == lOld->VarName; })))
	{
		AddLocalIssue(aIssues, *lWorkingEntry, nullptr, FText::Format(LOCTEXT("LocalNameCollision",
			"Rename the parameter or local variable named {0} in this function, then retry."),
			FText::FromName(lOld->VarName)));
		return false;
	}

	const bool lDefault = lFieldName == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, DefaultValue);
	TArray<UK2Node *> lReferences;
	if (lRename || lRemove || lType)
	{
		TArray<UEdGraph *> lScopeGraphs { lWorkingGraph };
		lWorkingGraph->GetAllChildrenGraphs(lScopeGraphs);
		for (const UEdGraph * const lGraph : lScopeGraphs)
		{
			for (UEdGraphNode * const lGraphNode : lGraph->Nodes)
			{
				if (UK2Node * const lNode = Cast<UK2Node>(lGraphNode); lNode && lNode->ReferencesVariable(lNew->VarName, lScope))
					lReferences.Add(lNode);
			}
		}
	}
	TArray<FLocalPinUpdate> lUpdates;
	TArray<FLocalWireConversion> lConversions;
	if (lType)
		PlanLocalTypeChange(lReferences, lOld->VarType, aWorking->GeneratedClass, lUpdates, lConversions, aIssues);
	if (lRemove)
	{
		for (UK2Node * const lNode : lReferences)
		{
			if (!lNode->IsA<UK2Node_VariableGet>() && !lNode->IsA<UK2Node_VariableSet>())
				AddLocalIssue(aIssues, *lNode, nullptr, LOCTEXT("LocalRemovalAccess", "Replace or remove this variable access, then retry."));
			for (const UEdGraphPin * const lPin : lNode->Pins)
			{
				if (lPin && !lPin->ParentPin && lPin->HasAnyConnections())
					AddLocalIssue(aIssues, *lNode, lPin, LOCTEXT("LocalRemovalWire",
						"Reconnect this use to another variable or a literal. For a Set node, reconnect the execution path around it before retrying."));
			}
		}
	}
	if ((lDefault && !CanKeepLiteral(lOld->DefaultValue, lOld->VarType, lNew->VarType))
		|| (lType && lNew->DefaultValue != lOld->DefaultValue && !CanKeepLiteral(lNew->DefaultValue, lNew->VarType, lOld->VarType)))
	{
		AddLocalIssue(aIssues, *lWorkingEntry, nullptr, FText::Format(LOCTEXT("LocalDefaultType",
			"The default value of {0} cannot be preserved with this type. Edit or clear the working default in My Blueprint before retrying."),
			FText::FromName(lNew->VarName)));
	}
	if (!aIssues.IsEmpty())
		return false;

	const FProperty * const lField = lRemove ? nullptr : FindFProperty<FProperty>(FBPVariableDescription::StaticStruct(),
		lRestore ? GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType) : lFieldName);
	if (!lRemove && !CanCopyProperty(lField, lField, lOld, *aRevision->GetOutermost()))
	{
		AddLocalIssue(aIssues, *lWorkingEntry, nullptr, FText::Format(LOCTEXT("LocalFieldDependency",
			"Cannot restore {0} for {1} from this revision. Restore its referenced type or object in the working project, or set a replacement manually."),
			FText::FromName(lRestore ? GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType) : lFieldName),
			FText::FromName(lOld->VarName)));
		return false;
	}
	if (lRestore && lOld->DefaultValue.Contains(aRevision->GetOutermost()->GetName(), ESearchCase::CaseSensitive))
	{
		AddLocalIssue(aIssues, *lWorkingEntry, nullptr, FText::Format(LOCTEXT("LocalDefaultDependency",
			"The default value of {0} refers to an object in the historical Blueprint. Restore that object or set a replacement manually."),
			FText::FromName(lOld->VarName)));
		return false;
	}
	if ((lRestore || lFieldName == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, RepNotifyFunc))
		&& !lOld->RepNotifyFunc.IsNone() && (!lSkeleton || !lSkeleton->FindFunctionByName(lOld->RepNotifyFunc)))
	{
		AddLocalIssue(aIssues, *lWorkingEntry, nullptr, FText::Format(LOCTEXT("LocalCallbackDependency",
			"Restore the callback {0} in the working Blueprint or choose a replacement callback."),
			FText::FromName(lOld->RepNotifyFunc)));
		return false;
	}
	if (!lRestore && !lRemove && lField->Identical_InContainer(lNew, lOld))
		return false;

	const FScopedTransaction lTransaction(LOCTEXT("RevertLocalVariable", "Revert local variable change to compared revision"));
	aWorking->Modify();
	lWorkingEntry->Modify();
	if (lRestore)
		lWorkingEntry->LocalVariables.Add(*lOld);
	else if (lRemove)
	{
		lWorkingEntry->LocalVariables.RemoveAll(lMatch);
		for (UK2Node * const lNode : lReferences)
		{
			lNode->GetGraph()->Modify();
			lNode->Modify();
			lNode->DestroyNode();
		}
	}
	else if (lRename)
	{
		const FName lPreviousName = lNew->VarName;
		const FName lRestoredName = lOld->VarName;
		lNew->VarName = lRestoredName;
		lNew->FriendlyName = FName::NameToDisplayString(lRestoredName.ToString(), lNew->VarType.PinCategory == UEdGraphSchema_K2::PC_Boolean);
		// Update only references in this variable's scope, including references in collapsed subgraphs.
		for (UK2Node * const lNode : lReferences)
		{
			lNode->Modify();
			lNode->HandleVariableRenamed(aWorking, aWorking->GeneratedClass, lNode->GetGraph(), lPreviousName, lRestoredName);
		}
	}
	else
	{
		lField->CopyCompleteValue_InContainer(lNew, lOld);
		if (lType)
			ApplyLocalTypeChange(lNew->VarType, lUpdates, lConversions);
	}
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(aWorking);
	return true;
}

#undef LOCTEXT_NAMESPACE
