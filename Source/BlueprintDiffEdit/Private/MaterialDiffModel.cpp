#include "MaterialDiffModel.h"

#include "EdGraph/EdGraphPin.h"
#include "GraphDiffControl.h"
#include "MaterialGraph/MaterialGraph.h"
#include "MaterialGraph/MaterialGraphNode.h"
#include "MaterialGraph/MaterialGraphNode_Root.h"
#include "MaterialGraph/MaterialGraphSchema.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialInstanceConstant.h"

#define LOCTEXT_NAMESPACE "MaterialDiffEdit"

namespace
{
	UMaterialGraph * BuildGraph(UMaterial & aMaterial, const FString & aAssetName)
	{
		UMaterialGraph * const lGraph = NewObject<UMaterialGraph>(&aMaterial, NAME_None, RF_Transient);
		aMaterial.MaterialGraph = lGraph;
		lGraph->Material = &aMaterial;
		lGraph->Schema = UMaterialGraphSchema::StaticClass();
		lGraph->OriginalMaterialFullName = aAssetName;
		lGraph->RebuildGraph();
		lGraph->bEditable = false;
		return lGraph;
	}

	FGuid GetExpressionId(const UMaterialGraphNode & aNode)
	{
		return aNode.MaterialExpression ? aNode.MaterialExpression->GetMaterialExpressionId() : FGuid();
	}

	bool DiffGraph(UMaterialGraph & aRevision, UMaterialGraph & aWorking, FBlueprintGraphDiffs & aDiffs)
	{
		TArray<FBlueprintNodeDifference> & lDifferences = aDiffs.ByGraphPair.Add({ &aRevision, &aWorking });
		if (aRevision.RootNode && aWorking.RootNode)
			aRevision.RootNode->NodeGuid = aWorking.RootNode->NodeGuid;

		TMap<FGuid, UMaterialGraphNode *> lRevisionNodes;
		for (UEdGraphNode * const lNode : aRevision.Nodes)
		{
			if (UMaterialGraphNode * const lMaterialNode = Cast<UMaterialGraphNode>(lNode))
			{
				const FGuid lId = GetExpressionId(*lMaterialNode);
				if (lId.IsValid())
				{
					lNode->NodeGuid = lId;
					lRevisionNodes.Add(lId, lMaterialNode);
				}
			}
		}

		for (UEdGraphNode * const lNode : aWorking.Nodes)
		{
			UMaterialGraphNode * const lWorking = Cast<UMaterialGraphNode>(lNode);
			UMaterialGraphNode * const lRevision = lWorking ? lRevisionNodes.FindRef(GetExpressionId(*lWorking)) : nullptr;
			if (!lRevision)
				continue;

			// Material graph node GUIDs are assigned by the editor. Match the saved expression IDs first.
			lRevision->NodeGuid = lWorking->NodeGuid;
			for (const FBlueprintSettingChange & lProperty : BlueprintDiffModel::FindChangedProperties(
				*lRevision->MaterialExpression, *lWorking->MaterialExpression, lNode->GetNodeTitle(ENodeTitleType::ListView)))
			{
				FDiffSingleResult lResult;
				lResult.Diff = EDiffType::NODE_PROPERTY;
				lResult.Category = lProperty.IsRemoval ? EDiffType::SUBTRACTION : EDiffType::MODIFICATION;
				lResult.DisplayString = lProperty.Label;
				lResult.ToolTip = FText::Format(LOCTEXT("PropertyValues", "Revision\n{0}\n\nWorking\n{1}"),
					lProperty.RevisionValue, lProperty.WorkingValue);
				lDifferences.Add({ lRevision, lWorking, MoveTemp(lResult) });
			}
		}

		TArray<FDiffSingleResult> lResults;
		FGraphDiffControl::DiffGraphs(&aRevision, &aWorking, lResults);
		for (FDiffSingleResult & lResult : lResults)
		{
			if (!lResult.IsRealDifference())
				continue;

			UEdGraphNode * const lFirst = lResult.Pin1 ? lResult.Pin1->GetOwningNode() : lResult.Node1;
			UEdGraphNode * const lSecond = lResult.Pin2 ? lResult.Pin2->GetOwningNode() : lResult.Node2;
			const auto lFindOwner = [lFirst, lSecond](const UEdGraph & aGraph) -> UEdGraphNode *
			{
				for (UEdGraphNode * const lNode : { lFirst, lSecond })
				{
					if (lNode && lNode->GetGraph() == &aGraph)
						return lNode;
				}
				return nullptr;
			};
			lResult.Node1 = nullptr;
			lResult.Node2 = nullptr;
			lResult.Pin1 = nullptr;
			lResult.Pin2 = nullptr;
			lResult.Object1 = nullptr;
			lResult.Object2 = nullptr;
			lDifferences.Add({ lFindOwner(aRevision), lFindOwner(aWorking), MoveTemp(lResult) });
		}
		return !lDifferences.IsEmpty();
	}

	void GatherChangedSubgraphs(UMaterialGraph & aRevision, UMaterialGraph & aWorking,
		FBlueprintGraphDiffs & aDiffs, TArray<FBlueprintGraphPair> & aChanged)
	{
		TMap<FGuid, UMaterialGraph *> lWorkingGraphs;
		for (UEdGraph * const lGraph : aWorking.SubGraphs)
		{
			auto * const lMaterialGraph = Cast<UMaterialGraph>(lGraph);
			if (lMaterialGraph && lMaterialGraph->SubgraphExpression)
				lWorkingGraphs.Add(lMaterialGraph->SubgraphExpression->GetMaterialExpressionId(), lMaterialGraph);
		}
		for (UEdGraph * const lGraph : aRevision.SubGraphs)
		{
			auto * const lRevision = Cast<UMaterialGraph>(lGraph);
			if (!lRevision || !lRevision->SubgraphExpression)
				continue;

			const FGuid lId = lRevision->SubgraphExpression->GetMaterialExpressionId();
			if (UMaterialGraph * const lWorking = lId.IsValid() ? lWorkingGraphs.FindRef(lId) : nullptr)
			{
				if (DiffGraph(*lRevision, *lWorking, aDiffs))
					aChanged.Add({ lRevision, lWorking });
				GatherChangedSubgraphs(*lRevision, *lWorking, aDiffs, aChanged);
			}
		}
	}
}

bool MaterialDiffModel::Supports(const UObject * aObject)
{
	return aObject && (aObject->IsA<UMaterial>() || aObject->IsA<UMaterialInstanceConstant>());
}

FBlueprintGraphChange MaterialDiffModel::FindChangedGraphs(UMaterial & aRevision, UMaterial & aWorking, FBlueprintGraphDiffs & aDiffs)
{
	FBlueprintGraphChange lChange;
	UMaterialGraph * const lWorking = aWorking.MaterialGraph;
	if (!lWorking)
		return lChange;

	UMaterialGraph * const lRevision = aRevision.MaterialGraph ? aRevision.MaterialGraph.Get()
		: BuildGraph(aRevision, lWorking->OriginalMaterialFullName);
	lChange.Root = { lRevision, lWorking };
	lChange.HasRootChanges = DiffGraph(*lRevision, *lWorking, aDiffs);
	GatherChangedSubgraphs(*lRevision, *lWorking, aDiffs, lChange.ChangedChildren);
	return lChange;
}

#undef LOCTEXT_NAMESPACE
