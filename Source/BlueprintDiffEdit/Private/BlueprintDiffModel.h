#pragma once

#include "CoreMinimal.h"
#include "DiffResults.h"

class UBlueprint;
class UEdGraph;
class UEdGraphNode;
class UWidgetBlueprint;

struct FBlueprintGraphPair
{
	TWeakObjectPtr<UEdGraph> Revision;
	TWeakObjectPtr<UEdGraph> Working;

	bool operator==(const FBlueprintGraphPair & aOther) const = default;

	friend uint32 GetTypeHash(const FBlueprintGraphPair & aPair)
	{
		return HashCombine(GetTypeHash(aPair.Revision), GetTypeHash(aPair.Working));
	}
};

struct FBlueprintGraphChange
{
	FBlueprintGraphPair Root;
	TArray<FBlueprintGraphPair> ChangedChildren;
	bool HasRootChanges = false;
};

enum class EBlueprintSettingKind : uint8
{
	None,
	ClassDefault,
	ClassSetting,
	MemberProperty,
	MemberMetadata,
	Member,
	DispatcherSignature
};

struct FBlueprintSettingTarget
{
	EBlueprintSettingKind Kind = EBlueprintSettingKind::None;
	FName Member;
	FName Property;
	bool IsDispatcher = false;

	bool operator==(const FBlueprintSettingTarget & aOther) const = default;
};

struct FBlueprintSettingChange
{
	FText Label;
	FText RevisionValue;
	FText WorkingValue;
	FBlueprintSettingTarget Target;
	bool IsRemoval = false;
};

struct FBlueprintWidgetChange
{
	FBlueprintSettingChange Values;
	FName WorkingWidget;
};

struct FBlueprintLocalVariableTarget
{
	FGuid Variable;
	FName Property;
	EDiffType::Category Category = EDiffType::CONTROL;

	bool CanRevert() const
	{
		return Variable.IsValid() && (Property.IsNone()
			? (Category == EDiffType::ADDITION || Category == EDiffType::SUBTRACTION)
			: Category == EDiffType::MODIFICATION);
	}
};

enum class EBlueprintGraphRevertKind : uint8
{
	None,
	Position,
	Comment,
	PinDefault,
	Link,
	AddedNode,
	RemovedNode,
	MathExpression,
	FunctionMetadata,
	FunctionMetadataKey,
	FunctionFlags,
	ParameterDefault
};

struct FBlueprintGraphRevertTarget
{
	EBlueprintGraphRevertKind Kind = EBlueprintGraphRevertKind::None;
	FName Member;
	uint32 FlagMask = 0;
	FGuid RevisionPin;
	FGuid WorkingPin;
	EDiffType::Type LinkKind = EDiffType::NO_DIFFERENCE;
};

struct FBlueprintNodeDifference
{
	TWeakObjectPtr<UEdGraphNode> RevisionNode;
	TWeakObjectPtr<UEdGraphNode> WorkingNode;
	FDiffSingleResult Display;
	FBlueprintLocalVariableTarget LocalVariable;
	FBlueprintGraphRevertTarget Revert;
};

struct FBlueprintRevertIssue
{
	TWeakObjectPtr<UEdGraphNode> Node;
	FText Description;
};

struct FBlueprintGraphDiffs
{
	explicit FBlueprintGraphDiffs(FName aRevisionSourcePackage = NAME_None)
		: RevisionSourcePackage(aRevisionSourcePackage)
	{
	}

	const FName RevisionSourcePackage;
	TMap<FBlueprintGraphPair, TArray<FBlueprintNodeDifference>> ByGraphPair;
};

namespace BlueprintDiffModel
{
	const TArray<FBlueprintNodeDifference> & GetGraphDifferences(const FBlueprintGraphPair & aPair, FBlueprintGraphDiffs & aDiffs);
	TArray<FBlueprintGraphChange> FindChangedGraphs(const UBlueprint * aRevision, const UBlueprint * aWorking,
		FBlueprintGraphDiffs * aCachedDiffs = nullptr);
	TArray<FBlueprintWidgetChange> FindChangedWidgets(const UWidgetBlueprint * aRevision, const UWidgetBlueprint * aWorking);
	TArray<FBlueprintSettingChange> FindChangedSettings(const UBlueprint * aRevision, const UBlueprint * aWorking,
		FName aRevisionSourcePackage = NAME_None);
	TArray<FBlueprintSettingChange> FindChangedProperties(const UObject & aRevision, const UObject & aWorking,
		const FText & aLabel);
	UEdGraph * FindDispatcherSignature(const UBlueprint * aBlueprint, FName aMember);
	bool RevertGraphChange(UBlueprint * aWorking, const UBlueprint * aRevision, const FBlueprintGraphPair & aGraphs,
		const FGuid & aRevisionNode, const FGuid & aWorkingNode, const FBlueprintGraphRevertTarget & aTarget,
		FText & aError, TArray<FBlueprintRevertIssue> & aIssues);
	bool RevertSetting(UBlueprint * aWorking, const UBlueprint * aRevision, const FBlueprintSettingTarget & aTarget, FText & aError);
	bool RevertLocalVariable(UBlueprint * aWorking, const UBlueprint * aRevision, const FBlueprintGraphPair & aGraphs,
		const FBlueprintLocalVariableTarget & aTarget, FText & aError, TArray<FBlueprintRevertIssue> & aIssues);
}
