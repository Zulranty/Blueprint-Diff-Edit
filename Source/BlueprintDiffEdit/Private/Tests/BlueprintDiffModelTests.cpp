#include "BlueprintDiffModel.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "BlueprintEditor.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetBlueprintGeneratedClass.h"
#include "Blueprint/WidgetTree.h"
#include "Components/CanvasPanel.h"
#include "Components/CanvasPanelSlot.h"
#include "Components/NamedSlot.h"
#include "Components/TextBlock.h"
#include "SBlueprintDiffEdit.h"
#include "BlueprintDiffGraphPanel.h"
#include "BlueprintEditorContext.h"
#include "BlueprintEditorModule.h"
#include "Containers/Ticker.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "EdGraphSchema_K2_Actions.h"
#include "Editor.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "GameFramework/Actor.h"
#include "K2Node_CallFunction.h"
#include "GraphDiffControl.h"
#include "K2Node_CommutativeAssociativeBinaryOperator.h"
#include "K2Node_Composite.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_IfThenElse.h"
#include "K2Node_Knot.h"
#include "K2Node_MathExpression.h"
#include "K2Node_VariableGet.h"
#include "Kismet/KismetMathLibrary.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "DiffUtils.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "UObject/SavePackage.h"
#include "UObject/UnrealType.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "ToolMenus.h"
#include "Framework/Docking/TabManager.h"
#include "Framework/Commands/InputBindingManager.h"
#include "Framework/Commands/UICommandList.h"
#include "Input/Events.h"
#include "ISinglePropertyView.h"
#include "Layout/ArrangedChildren.h"
#include "PropertyHandle.h"
#include "SMyBlueprint.h"
#include "Styling/AppStyle.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Layout/SSplitter.h"
#include "UObject/Linker.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "WidgetBlueprint.h"
#include "WidgetBlueprintEditor.h"
#include "WidgetReference.h"

/** Exercises the same graph and Blueprint settings filters as the diff list. */
BEGIN_DEFINE_SPEC(FBlueprintDiffModelTests, "BlueprintDiffEdit.Model",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	TStrongObjectPtr<UBlueprint> m_Revision;
	TStrongObjectPtr<UBlueprint> m_Working;
	UEdGraph * DoMakeFunction(UBlueprint * aBlueprint, FName aName);
	UEdGraph * DoAddNestedGraph(UEdGraph * aFunction);
END_DEFINE_SPEC(FBlueprintDiffModelTests)

static UBlueprint * CreateFixtureBlueprint()
{
	const FString lName = TEXT("/Temp/BlueprintDiffEditModel_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	return FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), CreatePackage(*lName),
		FName(TEXT("BP_DiffModel")), BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(),
		FName(TEXT("BlueprintDiffModel")));
}

static UWidgetBlueprint * CreateWidgetFixtureBlueprint(const FText & aText, UClass * aParent = UUserWidget::StaticClass())
{
	const FString lName = TEXT("/Temp/BlueprintDiffEditWidget_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	UWidgetBlueprint * const lBlueprint = CastChecked<UWidgetBlueprint>(FKismetEditorUtilities::CreateBlueprint(
		aParent, CreatePackage(*lName), FName(TEXT("WBP_DiffFixture")), BPTYPE_Normal,
		UWidgetBlueprint::StaticClass(), UWidgetBlueprintGeneratedClass::StaticClass(), FName(TEXT("BlueprintDiffWidget"))));
	UWidgetTree * const lTree = lBlueprint->WidgetTree;
	UCanvasPanel * const lCanvas = lTree->ConstructWidget<UCanvasPanel>(UCanvasPanel::StaticClass(), TEXT("RootCanvas"));
	lTree->RootWidget = lCanvas;
	UTextBlock * const lText = lTree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), TEXT("Caption"));
	lText->SetText(aText);
	lCanvas->AddChildToCanvas(lText);
	return lBlueprint;
}

UEdGraph * FBlueprintDiffModelTests::DoMakeFunction(UBlueprint * aBlueprint, FName aName)
{
	UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(aBlueprint, aName,
		UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
	FBlueprintEditorUtils::AddFunctionGraph<UClass>(aBlueprint, lGraph, true, nullptr);
	return lGraph;
}

UEdGraph * FBlueprintDiffModelTests::DoAddNestedGraph(UEdGraph * aFunction)
{
	FGraphNodeCreator<UK2Node_Composite> lCreator(*aFunction);
	UK2Node_Composite * const lNode = lCreator.CreateNode();
	lCreator.Finalize();
	return lNode->BoundGraph;
}

void FBlueprintDiffModelTests::Define()
{
	It("Shows case-only local variable renames in the function list", [this]
	{
		const FName lFunction(TEXT("ReviewVariable"));
		UEdGraph * const lOldGraph = DoMakeFunction(m_Revision.Get(), lFunction);
		UEdGraph * const lNewGraph = DoMakeFunction(m_Working.Get(), lFunction);
		auto * const lOldEntry = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lOldGraph));
		auto * const lNewEntry = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lNewGraph));

		FBPVariableDescription lVariable;
		lVariable.VarName = TEXT("local_State");
		lVariable.VarGuid = FGuid::NewGuid();
		lVariable.VarType.PinCategory = UEdGraphSchema_K2::PC_Int;
		lOldEntry->LocalVariables.Add(lVariable);
		lNewEntry->LocalVariables.Add(lVariable);
		TestTrue(TEXT("Identical spelling produces no graph row"),
			BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get()).IsEmpty());

		lNewEntry->LocalVariables[0].VarName = TEXT("Local_State");
		FBlueprintGraphDiffs lCache;
		const auto lGraphs = BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get(), &lCache);
		if (!TestEqual(TEXT("One changed graph is listed"), lGraphs.Num(), 1))
			return;
		TestTrue(TEXT("The listed graph is the owning function"), lGraphs[0].Root.Working.Get() == lNewGraph && lGraphs[0].HasRootChanges);

		const auto & lDiffs = BlueprintDiffModel::GetGraphDifferences(lGraphs[0].Root, lCache);
		if (!TestEqual(TEXT("The spelling change produces exactly one row"), lDiffs.Num(), 1))
			return;
		TestTrue(TEXT("The row shows both spellings exactly"), lDiffs[0].Display.DisplayString.ToString().Equals(
			TEXT("Rename local variable: local_State -> Local_State"), ESearchCase::CaseSensitive));
		TestEqual(TEXT("The row identifies the actual working local variable"), lDiffs[0].LocalVariable.Variable, lVariable.VarGuid);
	});

	It("Ignores revision package remapping in local variable types", [this]
	{
		const FName lFunction(TEXT("ReviewType"));
		UEdGraph * const lOldGraph = DoMakeFunction(m_Revision.Get(), lFunction);
		UEdGraph * const lNewGraph = DoMakeFunction(m_Working.Get(), lFunction);
		auto * const lOldEntry = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lOldGraph));
		auto * const lNewEntry = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lNewGraph));

		FBPVariableDescription lVariable;
		lVariable.VarName = TEXT("Local_Reference");
		lVariable.VarGuid = FGuid::NewGuid();
		lVariable.VarType.PinCategory = UEdGraphSchema_K2::PC_Object;
		lVariable.VarType.PinSubCategoryObject = m_Revision->GeneratedClass.Get();
		lOldEntry->LocalVariables.Add(lVariable);
		lVariable.VarType.PinSubCategoryObject = m_Working->GeneratedClass.Get();
		lNewEntry->LocalVariables.Add(lVariable);
		const FName lSourcePackage = m_Working->GetOutermost()->GetFName();

		TestTrue(TEXT("The compared class instances are different"),
			lOldEntry->LocalVariables[0].VarType.PinSubCategoryObject != lVariable.VarType.PinSubCategoryObject);
		FBlueprintGraphDiffs lCache(lSourcePackage);
		TestTrue(TEXT("The temporary package alone does not list the function as changed"),
			BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get(), &lCache).IsEmpty());
		FBlueprintGraphDiffs lRefresh(lSourcePackage);
		TestTrue(TEXT("A separate graph refresh also omits the type row"),
			BlueprintDiffModel::GetGraphDifferences({ lOldGraph, lNewGraph }, lRefresh).IsEmpty());

		const auto lHasTypeRow = [&](FName aSourcePackage)
		{
			FBlueprintGraphDiffs lChanges(aSourcePackage);
			const auto & lDiffs = BlueprintDiffModel::GetGraphDifferences({ lOldGraph, lNewGraph }, lChanges);
			return lDiffs.ContainsByPredicate([&](const FBlueprintNodeDifference & aDiff)
			{
				return aDiff.LocalVariable.Variable == lVariable.VarGuid
					&& aDiff.LocalVariable.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType);
			});
		};
		TestTrue(TEXT("The same class name at a different original path is still a difference"),
			lHasTypeRow(TEXT("/Game/Other/Original")));
		lNewEntry->LocalVariables[0].VarType.ContainerType = EPinContainerType::Array;
		TestTrue(TEXT("Changing the container is still a difference"), lHasTypeRow(lSourcePackage));
		lNewEntry->LocalVariables[0].VarType.ContainerType = EPinContainerType::None;
		lNewEntry->LocalVariables[0].VarType.PinSubCategoryObject = AActor::StaticClass();
		TestTrue(TEXT("Changing the class is still a difference"), lHasTypeRow(lSourcePackage));
	});

	It("Ignores revision package remapping in object pin defaults", [this]
	{
		const FName lFunction(TEXT("ReviewPinDefault"));
		UEdGraph * const lOldGraph = DoMakeFunction(m_Revision.Get(), lFunction);
		UEdGraph * const lNewGraph = DoMakeFunction(m_Working.Get(), lFunction);
		const auto lAddBranch = [](UEdGraph & aGraph)
		{
			FGraphNodeCreator<UK2Node_IfThenElse> lCreator(aGraph);
			auto * const lBranch = lCreator.CreateNode();
			lCreator.Finalize();
			return lBranch;
		};
		auto * const lOldBranch = lAddBranch(*lOldGraph);
		auto * const lNewBranch = lAddBranch(*lNewGraph);
		lNewBranch->NodeGuid = lOldBranch->NodeGuid;
		const FName lPinName(TEXT("ParentClass"));
		UEdGraphPin * const lOldPin = lOldBranch->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Class, AActor::StaticClass(), lPinName);
		UEdGraphPin * const lNewPin = lNewBranch->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Class, AActor::StaticClass(), lPinName);
		lOldPin->DefaultObject = m_Revision->GeneratedClass.Get();
		lNewPin->DefaultObject = m_Working->GeneratedClass.Get();
		const FName lSourcePackage = m_Working->GetOutermost()->GetFName();

		TestTrue(TEXT("The compared pin defaults use different loaded paths"),
			lOldPin->GetDefaultAsString() != lNewPin->GetDefaultAsString());
		FBlueprintGraphDiffs lCache(lSourcePackage);
		TestTrue(TEXT("The temporary package alone does not list the function as changed"),
			BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get(), &lCache).IsEmpty());

		const auto lHasDefaultRow = [&](FName aSourcePackage)
		{
			FBlueprintGraphDiffs lChanges(aSourcePackage);
			const auto & lDiffs = BlueprintDiffModel::GetGraphDifferences({ lOldGraph, lNewGraph }, lChanges);
			return lDiffs.ContainsByPredicate([&](const FBlueprintNodeDifference & aDiff)
			{
				return aDiff.Revert.Kind == EBlueprintGraphRevertKind::PinDefault && aDiff.Revert.WorkingPin == lNewPin->PinId;
			});
		};
		TestTrue(TEXT("The same class name at a different original path is still a difference"),
			lHasDefaultRow(TEXT("/Game/Other/Original")));
		lNewPin->DefaultObject = AActor::StaticClass();
		TestTrue(TEXT("Changing the class is still a difference"), lHasDefaultRow(lSourcePackage));
		lNewPin->DefaultObject = nullptr;
		TestTrue(TEXT("Clearing the reference is still a difference"), lHasDefaultRow(lSourcePackage));

		lOldPin->DefaultValue = lOldPin->GetDefaultAsString();
		lOldPin->DefaultObject = nullptr;
		lNewPin->DefaultValue = m_Working->GeneratedClass->GetPathName();
		lOldPin->PinType.PinCategory = UEdGraphSchema_K2::PC_String;
		lNewPin->PinType.PinCategory = UEdGraphSchema_K2::PC_String;
		TestTrue(TEXT("Changing a string that happens to contain an asset path is still a difference"), lHasDefaultRow(lSourcePackage));
	});

	It("Matches reordered OR pins by identity and still reports actual rewiring", [this]
	{
		const FName lFunction(TEXT("ReviewReorderedPins"));
		UEdGraph * const lOldGraph = DoMakeFunction(m_Revision.Get(), lFunction);
		UEdGraph * const lNewGraph = DoMakeFunction(m_Working.Get(), lFunction);
		const UFunction * const lBooleanOr = UKismetMathLibrary::StaticClass()->FindFunctionByName(
			GET_FUNCTION_NAME_CHECKED(UKismetMathLibrary, BooleanOR));
		if (!TestNotNull(TEXT("Boolean OR function"), lBooleanOr))
			return;

		const auto lCreateOr = [lBooleanOr](UEdGraph & aGraph)
		{
			FGraphNodeCreator<UK2Node_CommutativeAssociativeBinaryOperator> lCreator(aGraph);
			auto * const lNode = lCreator.CreateNode();
			lNode->SetFromFunction(lBooleanOr);
			lCreator.Finalize();
			return lNode;
		};
		const auto lCreateBranch = [](UEdGraph & aGraph)
		{
			FGraphNodeCreator<UK2Node_IfThenElse> lCreator(aGraph);
			auto * const lNode = lCreator.CreateNode();
			lCreator.Finalize();
			return lNode;
		};
		const auto lPairNodes = [](const UEdGraphNode & aOld, UEdGraphNode & aNew)
		{
			aNew.NodeGuid = aOld.NodeGuid;
			for (UEdGraphPin * const lPin : aNew.Pins)
				lPin->PinId = aOld.FindPinChecked(lPin->PinName, lPin->Direction)->PinId;
		};

		auto * const lOldOr = lCreateOr(*lOldGraph);
		auto * const lNewOr = lCreateOr(*lNewGraph);
		auto * const lOldSource = lCreateOr(*lOldGraph);
		auto * const lNewSource = lCreateOr(*lNewGraph);
		auto * const lOldOther = lCreateOr(*lOldGraph);
		auto * const lNewOther = lCreateOr(*lNewGraph);
		auto * const lOldBranch = lCreateBranch(*lOldGraph);
		auto * const lNewBranch = lCreateBranch(*lNewGraph);
		lPairNodes(*lOldOr, *lNewOr);
		lPairNodes(*lOldSource, *lNewSource);
		lPairNodes(*lOldOther, *lNewOther);
		lPairNodes(*lOldBranch, *lNewBranch);

		const FName lInputName(TEXT("B"));
		const FName lOutputName = UEdGraphSchema_K2::PN_ReturnValue;
		UEdGraphPin * const lOldInput = lOldOr->FindPinChecked(lInputName, EGPD_Input);
		UEdGraphPin * const lInput = lNewOr->FindPinChecked(lInputName, EGPD_Input);
		UEdGraphPin * const lOutput = lNewOr->FindPinChecked(lOutputName, EGPD_Output);
		lOldInput->MakeLinkTo(lOldSource->FindPinChecked(lOutputName, EGPD_Output));
		lInput->MakeLinkTo(lNewSource->FindPinChecked(lOutputName, EGPD_Output));
		lOldOr->FindPinChecked(lOutputName, EGPD_Output)->MakeLinkTo(lOldBranch->GetConditionPin());
		lOutput->MakeLinkTo(lNewBranch->GetConditionPin());
		lNewOr->Pins.Swap(lNewOr->Pins.Find(lInput), lNewOr->Pins.Find(lOutput));

		TArray<FDiffSingleResult> lNative;
		FGraphDiffControl::DiffGraphs(lOldGraph, lNewGraph, lNative);
		TestTrue(TEXT("The native positional comparison reproduces the spurious link row"), lNative.ContainsByPredicate(
			[](const FDiffSingleResult & aDiff) { return aDiff.Diff == EDiffType::PIN_LINKEDTO_NODE; }));
		TestTrue(TEXT("Changing only pin order does not list the function as changed"),
			BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get()).IsEmpty());

		lInput->BreakAllPinLinks();
		lInput->MakeLinkTo(lNewOther->FindPinChecked(lOutputName, EGPD_Output));
		FBlueprintGraphDiffs lCache;
		const auto lGraphs = BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get(), &lCache);
		if (!TestEqual(TEXT("An actual rewire lists the function as changed"), lGraphs.Num(), 1))
			return;
		const auto & lDiffs = BlueprintDiffModel::GetGraphDifferences(lGraphs[0].Root, lCache);
		TestTrue(TEXT("The moved link belongs to B with matching revision and working pin IDs"), lDiffs.ContainsByPredicate(
			[&](const FBlueprintNodeDifference & aDiff)
			{
				return aDiff.Display.Diff == EDiffType::PIN_LINKEDTO_NODE && aDiff.Revert.RevisionPin == lOldInput->PinId
					&& aDiff.Revert.WorkingPin == lInput->PinId;
			}));
		TestFalse(TEXT("The unchanged OR output has no diff row"), lDiffs.ContainsByPredicate(
			[&](const FBlueprintNodeDifference & aDiff) { return aDiff.Revert.WorkingPin == lOutput->PinId; }));
	});

	It("Shows exact signature and compiled flag differences", [this]
	{
		const FName lName(TEXT("FunctionSettings"));
		UEdGraph * const lOldGraph = DoMakeFunction(m_Revision.Get(), lName);
		UEdGraph * const lNewGraph = DoMakeFunction(m_Working.Get(), lName);
		FKismetEditorUtilities::CompileBlueprint(m_Revision.Get());
		FKismetEditorUtilities::CompileBlueprint(m_Working.Get());

		UFunction * const lCompiled = m_Working->GeneratedClass->FindFunctionByName(lName, EIncludeSuperFlag::ExcludeSuper);
		if (!TestNotNull(TEXT("Working Blueprint owns the compiled function"), lCompiled))
			return;
		lCompiled->FunctionFlags |= FUNC_RequiredAPI;
		UK2Node_FunctionEntry * const lOld = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lOldGraph));
		UK2Node_FunctionEntry * const lNew = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lNewGraph));
		lOld->SetExtraFlags(lOld->GetExtraFlags() & ~FUNC_BlueprintEvent);
		lNew->SetExtraFlags(lNew->GetExtraFlags() | FUNC_BlueprintEvent | 0x10);

		FEdGraphPinType lInt;
		lInt.PinCategory = UEdGraphSchema_K2::PC_Int;
		FEdGraphPinType lString;
		lString.PinCategory = UEdGraphSchema_K2::PC_String;
		lOld->CreateUserDefinedPin(TEXT("Value"), lInt, EGPD_Output);
		lOld->CreateUserDefinedPin(TEXT("Label"), lString, EGPD_Output);
		lOld->CreateUserDefinedPin(TEXT("Removed"), lInt, EGPD_Output);
		lNew->CreateUserDefinedPin(TEXT("Label"), lString, EGPD_Output);
		lNew->CreateUserDefinedPin(TEXT("Value"), lString, EGPD_Output);
		lNew->CreateUserDefinedPin(TEXT("Added"), lString, EGPD_Output);
		lOld->UserDefinedPins[0]->PinDefaultValue = TEXT("7");
		lNew->UserDefinedPins[1]->PinDefaultValue = TEXT("seven");
		FBPVariableDescription lOldLocal;
		lOldLocal.VarName = TEXT("RemovedLocal");
		lOldLocal.VarGuid = FGuid::NewGuid();
		lOldLocal.VarType = lInt;
		lOld->LocalVariables.Add(lOldLocal);
		FBPVariableDescription lNewLocal = lOldLocal;
		lNewLocal.VarName = TEXT("AddedLocal");
		lNewLocal.VarGuid = FGuid::NewGuid();
		lNew->LocalVariables.Add(lNewLocal);
		TArray<UK2Node_FunctionResult *> lResults;
		lNewGraph->GetNodesOfClass(lResults);
		if (lResults.IsEmpty())
		{
			FGraphNodeCreator<UK2Node_FunctionResult> lCreator(*lNewGraph);
			UK2Node_FunctionResult * const lResult = lCreator.CreateNode();
			lCreator.Finalize();
			lResults.Add(lResult);
		}
		lResults[0]->CreateUserDefinedPin(TEXT("Result"), lInt, EGPD_Input);

		FBlueprintGraphDiffs lCache;
		const auto & lDiffs = BlueprintDiffModel::GetGraphDifferences({ lOldGraph, lNewGraph }, lCache);
		const auto lHas = [&](const FString & aExpected)
		{
			return lDiffs.ContainsByPredicate([&](const FBlueprintNodeDifference & aDiff)
			{
				return aDiff.Display.DisplayString.ToString().Equals(aExpected, ESearchCase::CaseSensitive);
			});
		};
		const FString lInteger = UEdGraphSchema_K2::TypeToText(lInt).ToString();
		const FString lText = UEdGraphSchema_K2::TypeToText(lString).ToString();
		TestTrue(TEXT("A generated-only flag shows both states"), lHas(TEXT("Compiled · Required API · Off → On")));
		TestTrue(TEXT("A previously unnamed function flag has a name"), lHas(TEXT("Blueprint Event · Off → On")));
		TestTrue(TEXT("An unassigned flag bit has its own row"), lHas(TEXT("Flag bit 0x00000010 · Off → On")));
		TestTrue(TEXT("Parameter type shows both types"), lHas(TEXT("Inputs · Value · ") + lInteger + TEXT(" → ") + lText));
		TestTrue(TEXT("Parameter default shows the previous and current values"), lHas(TEXT("Inputs · Value · Default · 7 → seven")));
		TestTrue(TEXT("Parameter order compares shared parameters"), lHas(TEXT("Inputs order · Value, Label → Label, Value")));
		TestTrue(TEXT("Removed parameter shows its previous type"), lHas(TEXT("Inputs · Removed · ") + lInteger + TEXT(" → Not present")));
		TestTrue(TEXT("Added parameter shows its current type"), lHas(TEXT("Inputs · Added · Not present → ") + lText));
		TestTrue(TEXT("Output parameter shows its current type"), lHas(TEXT("Outputs · Result · Not present → ") + lInteger));

		const auto lHasCategory = [&](const TCHAR * aLabel, EDiffType::Category aCategory)
		{
			return lDiffs.ContainsByPredicate([&](const FBlueprintNodeDifference & aDiff)
			{
				return aDiff.Display.DisplayString.ToString().Contains(aLabel) && aDiff.Display.Category == aCategory;
			});
		};
		TestTrue(TEXT("Unreal's local variable removal uses the deletion category"),
			lHasCategory(TEXT("<< RemovedLocal >> removed"), EDiffType::SUBTRACTION));
		TestTrue(TEXT("Unreal's new local variable uses the addition category"),
			lHasCategory(TEXT("<< AddedLocal >> added"), EDiffType::ADDITION));
		TestTrue(TEXT("Removed local label displays just the quoted variable name"),
			lHas(TEXT("Local variable << RemovedLocal >> removed")));
		TestTrue(TEXT("Added local label displays just the quoted variable name"),
			lHas(TEXT("Local variable << AddedLocal >> added")));
		TestTrue(TEXT("Removed function parameters use the deletion category"),
			lHasCategory(TEXT("Inputs · Removed"), EDiffType::SUBTRACTION));
	});

	It("Keeps only changed functions and groups nested differences with their function", [this]
	{
		if (!TestNotNull(TEXT("Revision Blueprint"), m_Revision.Get()) || !TestNotNull(TEXT("Working Blueprint"), m_Working.Get()))
			return;

		const FName UNCHANGED(TEXT("Unchanged"));
		const FName NESTED(TEXT("Nested"));
		DoMakeFunction(m_Revision.Get(), UNCHANGED);
		DoMakeFunction(m_Working.Get(), UNCHANGED);
		UEdGraph * const lOldNestedFunction = DoMakeFunction(m_Revision.Get(), NESTED);
		UEdGraph * const lNewNestedFunction = DoMakeFunction(m_Working.Get(), NESTED);
		UEdGraph * const lOldNestedBody = DoAddNestedGraph(lOldNestedFunction);
		UEdGraph * const lNewNestedBody = DoAddNestedGraph(lNewNestedFunction);
		lNewNestedBody->GraphGuid = lOldNestedBody->GraphGuid;
		lNewNestedFunction->Nodes.Last()->NodeGuid = lOldNestedFunction->Nodes.Last()->NodeGuid;
		UEdGraph * const lOtherOldBody = DoAddNestedGraph(lOldNestedFunction);
		UEdGraph * const lOtherNewBody = DoAddNestedGraph(lNewNestedFunction);
		lOtherOldBody->GraphGuid = lOldNestedBody->GraphGuid;
		lOtherNewBody->GraphGuid = lOldNestedBody->GraphGuid;
		lNewNestedFunction->Nodes.Last()->NodeGuid = lOldNestedFunction->Nodes.Last()->NodeGuid;
		FGraphNodeCreator<UK2Node_IfThenElse> lBranch(*lNewNestedBody);
		lBranch.CreateNode();
		lBranch.Finalize();

		UEdGraph * const lRemoved = DoMakeFunction(m_Revision.Get(), FName(TEXT("Removed")));
		UEdGraph * const lAdded = DoMakeFunction(m_Working.Get(), FName(TEXT("Added")));
		UEdGraph * const lOldName = DoMakeFunction(m_Revision.Get(), FName(TEXT("OldName")));
		UEdGraph * const lNewName = DoMakeFunction(m_Working.Get(), FName(TEXT("NewName")));
		lNewName->GraphGuid = lOldName->GraphGuid;

		const TArray<FBlueprintGraphChange> lChanges = BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get());
		TestEqual(TEXT("Only changed function rows"), lChanges.Num(), 4);
		TestTrue(TEXT("Addition stays one-sided"), lChanges.ContainsByPredicate([lAdded](const FBlueprintGraphChange & aChange)
		{
			return aChange.Root.Working.Get() == lAdded && !aChange.Root.Revision.IsValid();
		}));
		TestTrue(TEXT("Removal stays one-sided"), lChanges.ContainsByPredicate([lRemoved](const FBlueprintGraphChange & aChange)
		{
			return aChange.Root.Revision.Get() == lRemoved && !aChange.Root.Working.IsValid();
		}));
		TestTrue(TEXT("A rename stays paired"), lChanges.ContainsByPredicate([lOldName, lNewName](const FBlueprintGraphChange & aChange)
		{
			return aChange.Root.Revision.Get() == lOldName && aChange.Root.Working.Get() == lNewName;
		}));
		const FBlueprintGraphChange * const lNested = lChanges.FindByPredicate([lNewNestedFunction](const FBlueprintGraphChange & aChange)
		{
			return aChange.Root.Working.Get() == lNewNestedFunction;
		});
		if (TestNotNull(TEXT("Function with changed nested graph"), lNested)
			&& TestEqual(TEXT("One paired nested change"), lNested->ChangedChildren.Num(), 1))
		{
			TestEqual(TEXT("Revision nested graph"), lNested->ChangedChildren[0].Revision.Get(), lOldNestedBody);
			TestEqual(TEXT("Working nested graph"), lNested->ChangedChildren[0].Working.Get(), lNewNestedBody);
		}
	});

	It("Ignores rebuilt Math Expression graphs and shows authored changes on the owner", [this]
	{
		const auto lAddExpression = [](UEdGraph & aGraph)
		{
			FGraphNodeCreator<UK2Node_MathExpression> lCreator(aGraph);
			UK2Node_MathExpression * const lNode = lCreator.CreateNode();
			lCreator.Finalize();
			lNode->OnRenameNode(TEXT("a + b / 1000000"));
			return lNode;
		};
		UEdGraph * const lOldFunction = DoMakeFunction(m_Revision.Get(), TEXT("Calculate"));
		UEdGraph * const lWorkingFunction = DoMakeFunction(m_Working.Get(), TEXT("Calculate"));
		UK2Node_MathExpression * const lOldExpression = lAddExpression(*lOldFunction);
		UK2Node_MathExpression * const lOldCopy = lAddExpression(*lOldFunction);
		UK2Node_MathExpression * const lWorkingExpression = lAddExpression(*lWorkingFunction);
		UK2Node_MathExpression * const lWorkingCopy = lAddExpression(*lWorkingFunction);
		lWorkingExpression->NodeGuid = lOldExpression->NodeGuid;
		lWorkingCopy->NodeGuid = lOldCopy->NodeGuid;
		for (UK2Node_MathExpression * lNode : { lOldCopy, lWorkingExpression, lWorkingCopy })
			lNode->BoundGraph->GraphGuid = lOldExpression->BoundGraph->GraphGuid;
		lWorkingCopy->BoundGraph->Rename(TEXT("RegeneratedExpression"), nullptr, REN_DontCreateRedirectors);
		for (UEdGraphNode * lNode : lWorkingExpression->BoundGraph->Nodes)
		{
			lNode->CreateNewGuid();
			for (UEdGraphPin * lPin : lNode->Pins)
				lPin->PinId = FGuid::NewGuid();
		}

		UEdGraphPin * const lOldInput = lOldExpression->FindPin(TEXT("a"), EGPD_Input);
		UEdGraphPin * const lWorkingInput = lWorkingExpression->FindPin(TEXT("a"), EGPD_Input);
		if (!TestNotNull(TEXT("Revision expression input"), lOldInput)
			|| !TestNotNull(TEXT("Working expression input"), lWorkingInput))
		{
			return;
		}
		lWorkingInput->PinId = lOldInput->PinId;
		UK2Node_FunctionEntry * const lOldEntry = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lOldFunction));
		UK2Node_FunctionEntry * const lWorkingEntry = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lWorkingFunction));
		lWorkingEntry->NodeGuid = lOldEntry->NodeGuid;
		UEdGraphPin * const lOldSource = lOldEntry->CreateUserDefinedPin(TEXT("FirstValue"), lOldInput->PinType, EGPD_Output);
		lOldEntry->CreateUserDefinedPin(TEXT("SecondValue"), lOldInput->PinType, EGPD_Output);
		UEdGraphPin * const lWorkingSource = lWorkingEntry->CreateUserDefinedPin(TEXT("FirstValue"), lWorkingInput->PinType, EGPD_Output);
		UEdGraphPin * const lOtherSource = lWorkingEntry->CreateUserDefinedPin(TEXT("SecondValue"), lWorkingInput->PinType, EGPD_Output);
		lWorkingSource->PinId = lOldSource->PinId;
		lOldInput->MakeLinkTo(lOldSource);
		lWorkingInput->MakeLinkTo(lWorkingSource);

		TestEqual(TEXT("Duplicate GUIDs and rebuilt generated graphs do not make a function appear"),
			BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get()).Num(), 0);

		lWorkingInput->BreakLinkTo(lWorkingSource);
		lWorkingInput->MakeLinkTo(lOtherSource);
		FBlueprintGraphDiffs lLinkCache;
		const auto lRewired = BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get(), &lLinkCache);
		if (TestEqual(TEXT("An external rewire produces one function row"), lRewired.Num(), 1))
		{
			const auto & lDiffs = BlueprintDiffModel::GetGraphDifferences(lRewired[0].Root, lLinkCache);
			TestTrue(TEXT("The rewire on the expression shows both source pins"), lDiffs.ContainsByPredicate([&](const auto & aDiff)
			{
				const FString lLabel = aDiff.Display.DisplayString.ToString();
				return aDiff.WorkingNode.Get() == lWorkingExpression && aDiff.Display.Diff == EDiffType::PIN_LINKEDTO_NODE
					&& lLabel.Contains(TEXT("FirstValue")) && lLabel.Contains(TEXT("SecondValue"));
			}));
		}

		lWorkingInput->BreakLinkTo(lOtherSource);
		lWorkingInput->MakeLinkTo(lWorkingSource);
		lWorkingCopy->OnRenameNode(TEXT("a + b / 2000000"));
		FBlueprintGraphDiffs lFormulaCache;
		const auto lChanged = BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get(), &lFormulaCache);
		if (TestEqual(TEXT("A formula edit produces one function row"), lChanged.Num(), 1))
		{
			TestTrue(TEXT("Formula edits belong to the function, with no generated subgraph rows"),
				lChanged[0].HasRootChanges && lChanged[0].ChangedChildren.IsEmpty());
			const auto & lDiffs = BlueprintDiffModel::GetGraphDifferences(lChanged[0].Root, lFormulaCache);
			TestTrue(TEXT("The changed expression row shows both formulas and highlights their owners"),
				lDiffs.ContainsByPredicate([&](const auto & aDiff)
				{
					const FString lLabel = aDiff.Display.DisplayString.ToString();
					return aDiff.RevisionNode.Get() == lOldCopy && aDiff.WorkingNode.Get() == lWorkingCopy
						&& aDiff.Display.Diff == EDiffType::NODE_PROPERTY
						&& lLabel.Contains(TEXT("1000000")) && lLabel.Contains(TEXT("2000000"));
				}));
		}
	});

	It("Includes changed Event Graphs and groups collapsed graphs under them", [this]
	{
		if (!TestEqual(TEXT("Revision Event Graph count"), m_Revision->UbergraphPages.Num(), 1)
			|| !TestEqual(TEXT("Working Event Graph count"), m_Working->UbergraphPages.Num(), 1))
		{
			return;
		}

		UEdGraph * const lOldEvent = m_Revision->UbergraphPages[0];
		UEdGraph * const lWorkingEvent = m_Working->UbergraphPages[0];
		UEdGraph * const lOldChild = DoAddNestedGraph(lOldEvent);
		UEdGraph * const lWorkingChild = DoAddNestedGraph(lWorkingEvent);
		lWorkingChild->GraphGuid = lOldChild->GraphGuid;
		lWorkingEvent->Nodes.Last()->NodeGuid = lOldEvent->Nodes.Last()->NodeGuid;

		TestEqual(TEXT("Unchanged Event Graph is absent"),
			BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get()).Num(), 0);

		FGraphNodeCreator<UK2Node_IfThenElse> lNestedBranch(*lWorkingChild);
		lNestedBranch.CreateNode();
		lNestedBranch.Finalize();
		const auto lNestedChanges = BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get());
		if (TestEqual(TEXT("A child change produces one Event Graph row"), lNestedChanges.Num(), 1))
		{
			TestTrue(TEXT("The same Event Graph is paired across revisions"),
				lNestedChanges[0].Root.Revision.Get() == lOldEvent && lNestedChanges[0].Root.Working.Get() == lWorkingEvent);
			if (TestEqual(TEXT("One changed collapsed graph"), lNestedChanges[0].ChangedChildren.Num(), 1))
				TestEqual(TEXT("Working collapsed graph"), lNestedChanges[0].ChangedChildren[0].Working.Get(), lWorkingChild);
		}

		FGraphNodeCreator<UK2Node_IfThenElse> lEventBranch(*lWorkingEvent);
		lEventBranch.CreateNode();
		lEventBranch.Finalize();
		const auto lRootChanges = BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get());
		if (TestEqual(TEXT("Root and child changes share one Event Graph row"), lRootChanges.Num(), 1))
			TestTrue(TEXT("The Event Graph has a root difference"), lRootChanges[0].HasRootChanges);
	});

	It("Reports widget property, layout, addition and removal changes", [this]
	{
		const TStrongObjectPtr<UWidgetBlueprint> lRevision(CreateWidgetFixtureBlueprint(FText::FromString(TEXT("Before"))));
		const TStrongObjectPtr<UWidgetBlueprint> lWorking(CreateWidgetFixtureBlueprint(FText::FromString(TEXT("Before"))));
		ON_SCOPE_EXIT
		{
			lRevision->GetOutermost()->SetDirtyFlag(false);
			lWorking->GetOutermost()->SetDirtyFlag(false);
		};

		TestEqual(TEXT("Identical layouts have no changes"), BlueprintDiffModel::FindChangedWidgets(lRevision.Get(), lWorking.Get()).Num(), 0);
		UTextBlock * const lWorkingText = lWorking->WidgetTree->FindWidget<UTextBlock>(TEXT("Caption"));
		lWorkingText->SetText(FText::FromString(TEXT("After")));
		CastChecked<UCanvasPanelSlot>(lWorkingText->Slot)->SetPosition(FVector2D(82.0, 24.0));
		UCanvasPanel * const lWorkingRoot = CastChecked<UCanvasPanel>(lWorking->WidgetTree->RootWidget);
		UCanvasPanel * const lRevisionRoot = CastChecked<UCanvasPanel>(lRevision->WidgetTree->RootWidget);
		lWorkingRoot->AddChildToCanvas(lWorking->WidgetTree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), TEXT("NewLabel")));
		lRevisionRoot->AddChildToCanvas(lRevision->WidgetTree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), TEXT("OldLabel")));

		const auto lChanges = BlueprintDiffModel::FindChangedWidgets(lRevision.Get(), lWorking.Get());
		TestTrue(TEXT("Text comparison includes both values"), lChanges.ContainsByPredicate([](const FBlueprintWidgetChange & aChange)
		{
			return aChange.WorkingWidget == TEXT("Caption") && aChange.Values.RevisionValue.ToString().Contains(TEXT("Before"))
				&& aChange.Values.WorkingValue.ToString().Contains(TEXT("After"));
		}));
		TestTrue(TEXT("Slot position change is reported"), lChanges.ContainsByPredicate([](const FBlueprintWidgetChange & aChange)
		{
			return aChange.WorkingWidget == TEXT("Caption") && aChange.Values.Label.ToString().Contains(TEXT("slot"))
				&& aChange.Values.WorkingValue.ToString().Contains(TEXT("82"));
		}));
		TestTrue(TEXT("Added widget selects the workspace widget"), lChanges.ContainsByPredicate([](const FBlueprintWidgetChange & aChange)
		{
			return aChange.WorkingWidget == TEXT("NewLabel") && aChange.Values.Label.ToString().Contains(TEXT("(added)"));
		}));
		TestTrue(TEXT("Removed widget has no workspace target"), lChanges.ContainsByPredicate([](const FBlueprintWidgetChange & aChange)
		{
			return aChange.WorkingWidget.IsNone() && aChange.Values.Label.ToString().Contains(TEXT("OldLabel (removed)"));
		}));
	});

	It("Shows keys when a map key changes without changing its value", [this]
	{
		const FName VARIABLE(TEXT("ReviewMap"));
		FEdGraphPinType lType;
		lType.PinCategory = UEdGraphSchema_K2::PC_Name;
		lType.ContainerType = EPinContainerType::Map;
		lType.PinValueType.TerminalCategory = UEdGraphSchema_K2::PC_Int;
		for (UBlueprint * lBlueprint : { m_Revision.Get(), m_Working.Get() })
		{
			if (!TestTrue(TEXT("Map variable added"), FBlueprintEditorUtils::AddMemberVariable(lBlueprint, VARIABLE, lType)))
				return;
			FKismetEditorUtilities::CompileBlueprint(lBlueprint);
			const FMapProperty * const lMap = FindFProperty<FMapProperty>(lBlueprint->GeneratedClass, VARIABLE);
			if (!TestNotNull(TEXT("Generated map property"), lMap))
				return;
			FScriptMapHelper lHelper(lMap, lMap->ContainerPtrToValuePtr<void>(lBlueprint->GeneratedClass->GetDefaultObject()));
			const FName lKey = lBlueprint == m_Revision.Get() ? TEXT("OldKey") : TEXT("NewKey");
			const int32 lValue = 7;
			lHelper.AddPair(&lKey, &lValue);
		}
		const auto lChanges = BlueprintDiffModel::FindChangedSettings(m_Revision.Get(), m_Working.Get());
		TestTrue(TEXT("The class-default row shows both changed keys"), lChanges.ContainsByPredicate([](const auto & aChange)
		{
			return aChange.Label.ToString().Contains(TEXT("Class Defaults"))
				&& aChange.RevisionValue.ToString().Contains(TEXT("OldKey"))
				&& aChange.WorkingValue.ToString().Contains(TEXT("NewKey"));
		}));
	});

	It("Compares dispatcher class references by original package and object path", [this]
	{
		const FName lDispatcher(TEXT("OnTargetChanged"));
		const FName lParameter(TEXT("Target"));
		const FName lMapParameter(TEXT("TargetsByName"));
		const auto lAddDispatcher = [&](UBlueprint & aBlueprint)
		{
			FEdGraphPinType lDelegateType;
			lDelegateType.PinCategory = UEdGraphSchema_K2::PC_MCDelegate;
			if (!FBlueprintEditorUtils::AddMemberVariable(&aBlueprint, lDispatcher, lDelegateType))
				return static_cast<UK2Node_FunctionEntry *>(nullptr);

			UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(&aBlueprint, lDispatcher,
				UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			const UEdGraphSchema_K2 * const lSchema = GetDefault<UEdGraphSchema_K2>();
			lSchema->CreateDefaultNodesForGraph(*lGraph);
			lSchema->CreateFunctionGraphTerminators(*lGraph, static_cast<UClass *>(nullptr));
			lSchema->MarkFunctionEntryAsEditable(lGraph, true);
			aBlueprint.DelegateSignatureGraphs.Add(lGraph);
			auto * const lEntry = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lGraph));

			FEdGraphPinType lObjectType;
			lObjectType.PinCategory = UEdGraphSchema_K2::PC_Object;
			lObjectType.PinSubCategoryObject = aBlueprint.GeneratedClass.Get();
			lEntry->CreateUserDefinedPin(lParameter, lObjectType, EGPD_Output);

			FEdGraphPinType lMapType;
			lMapType.PinCategory = UEdGraphSchema_K2::PC_Name;
			lMapType.ContainerType = EPinContainerType::Map;
			lMapType.PinValueType = FEdGraphTerminalType::FromPinType(lObjectType);
			lEntry->CreateUserDefinedPin(lMapParameter, lMapType, EGPD_Output);
			return lEntry;
		};
		UK2Node_FunctionEntry * const lOld = lAddDispatcher(*m_Revision);
		UK2Node_FunctionEntry * const lNew = lAddDispatcher(*m_Working);
		if (!TestNotNull(TEXT("Revision dispatcher"), lOld) || !TestNotNull(TEXT("Working dispatcher"), lNew))
			return;

		const FName lOriginalPackage = m_Working->GetOutermost()->GetFName();
		const auto lIsDispatcher = [lDispatcher](const FBlueprintSettingChange & aChange)
		{
			return aChange.Target.Kind == EBlueprintSettingKind::DispatcherSignature && aChange.Target.Member == lDispatcher;
		};
		const auto lGetSettings = [&]() { return BlueprintDiffModel::FindChangedSettings(m_Revision.Get(), m_Working.Get(), lOriginalPackage); };
		TestTrue(TEXT("The test compares distinct class instances"),
			lOld->UserDefinedPins[0]->PinType.PinSubCategoryObject != lNew->UserDefinedPins[0]->PinType.PinSubCategoryObject);
		TestFalse(TEXT("Revision remapping suppresses the false object and map-value type changes"),
			lGetSettings().ContainsByPredicate(lIsDispatcher));
		TestTrue(TEXT("A genuinely different source package is reported"),
			BlueprintDiffModel::FindChangedSettings(m_Revision.Get(), m_Working.Get(), TEXT("/Game/Previous/Type"))
				.ContainsByPredicate(lIsDispatcher));

		const TStrongObjectPtr<UBlueprint> lDifferentType(CreateFixtureBlueprint());
		ON_SCOPE_EXIT { lDifferentType->GetOutermost()->SetDirtyFlag(false); };
		lNew->UserDefinedPins[1]->PinType.PinValueType.TerminalSubCategoryObject = lDifferentType->GeneratedClass.Get();
		const auto lChanged = lGetSettings();
		const FBlueprintSettingChange * const lSignature = lChanged.FindByPredicate(lIsDispatcher);
		if (TestNotNull(TEXT("Same-named class in a different package is reported"), lSignature))
		{
			TestTrue(TEXT("Revision details show the original class path"),
				lSignature->RevisionValue.ToString().Contains(m_Working->GeneratedClass->GetPathName()));
			TestTrue(TEXT("Working details show the replacement class path"),
				lSignature->WorkingValue.ToString().Contains(lDifferentType->GeneratedClass->GetPathName()));
		}

		lNew->UserDefinedPins[1]->PinType.PinValueType.TerminalSubCategoryObject = m_Working->GeneratedClass.Get();
		lNew->UserDefinedPins[0]->PinDefaultValue = TEXT("None");
		TestTrue(TEXT("Default changes still appear on otherwise identical types"), lGetSettings().ContainsByPredicate(lIsDispatcher));
	});

	It("Ignores revision package remapping in member variable types", [this]
	{
		const FName lObject(TEXT("SelfObject"));
		const FName lArray(TEXT("SelfArray"));
		const FName lMap(TEXT("SelfMap"));

		for (UBlueprint * const lBlueprint : { m_Revision.Get(), m_Working.Get() })
		{
			FEdGraphPinType lObjectType;
			lObjectType.PinCategory = UEdGraphSchema_K2::PC_Object;
			lObjectType.PinSubCategoryObject = lBlueprint->GeneratedClass.Get();

			FEdGraphPinType lArrayType = lObjectType;
			lArrayType.ContainerType = EPinContainerType::Array;

			FEdGraphPinType lMapType;
			lMapType.PinCategory = UEdGraphSchema_K2::PC_Name;
			lMapType.ContainerType = EPinContainerType::Map;
			lMapType.PinValueType = FEdGraphTerminalType::FromPinType(lObjectType);

			if (!TestTrue(TEXT("Object variable added"), FBlueprintEditorUtils::AddMemberVariable(lBlueprint, lObject, lObjectType))
				|| !TestTrue(TEXT("Array variable added"), FBlueprintEditorUtils::AddMemberVariable(lBlueprint, lArray, lArrayType))
				|| !TestTrue(TEXT("Map variable added"), FBlueprintEditorUtils::AddMemberVariable(lBlueprint, lMap, lMapType)))
			{
				return;
			}
		}

		const FName lSourcePackage = m_Working->GetOutermost()->GetFName();
		const auto lGetSettings = [&]() { return BlueprintDiffModel::FindChangedSettings(m_Revision.Get(), m_Working.Get(), lSourcePackage); };
		const auto lIsTypeChange = [](const FBlueprintSettingChange & aChange)
		{
			return aChange.Target.Kind == EBlueprintSettingKind::MemberProperty
				&& aChange.Target.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType);
		};
		TestFalse(TEXT("Object, array and map references to the original class are equivalent"),
			lGetSettings().ContainsByPredicate(lIsTypeChange));
		TestTrue(TEXT("A different original package still changes the type"),
			BlueprintDiffModel::FindChangedSettings(m_Revision.Get(), m_Working.Get(), TEXT("/Game/Other/Original"))
				.ContainsByPredicate(lIsTypeChange));

		const TStrongObjectPtr<UBlueprint> lDifferentType(CreateFixtureBlueprint());
		ON_SCOPE_EXIT { lDifferentType->GetOutermost()->SetDirtyFlag(false); };
		m_Working->NewVariables[FBlueprintEditorUtils::FindNewVariableIndex(m_Working.Get(), lObject)]
			.VarType.PinSubCategoryObject = lDifferentType->GeneratedClass.Get();
		m_Working->NewVariables[FBlueprintEditorUtils::FindNewVariableIndex(m_Working.Get(), lArray)]
			.VarType.ContainerType = EPinContainerType::Set;
		m_Working->NewVariables[FBlueprintEditorUtils::FindNewVariableIndex(m_Working.Get(), lMap)]
			.VarType.PinValueType.TerminalSubCategoryObject = AActor::StaticClass();

		const auto lChanged = lGetSettings();
		for (const FName lName : { lObject, lArray, lMap })
		{
			TestTrue(FString::Printf(TEXT("An actual change to %s is reported"), *lName.ToString()),
				lChanged.ContainsByPredicate([&](const FBlueprintSettingChange & aChange)
				{
					return lIsTypeChange(aChange) && aChange.Target.Member == lName;
				}));
		}
	});

	It("Reports class defaults and member variables without adding graph rows", [this]
	{
		if (!TestNotNull(TEXT("Revision Blueprint"), m_Revision.Get()) || !TestNotNull(TEXT("Working Blueprint"), m_Working.Get()))
			return;
		const TArray<FBlueprintSettingChange> lIdentical = BlueprintDiffModel::FindChangedSettings(m_Revision.Get(), m_Working.Get());
		TestEqual(TEXT("Identical settings are omitted"), lIdentical.Num(), 0);

		FEdGraphPinType lType;
		lType.PinCategory = UEdGraphSchema_K2::PC_Boolean;
		const FName ADDED_VARIABLE(TEXT("ReviewFlag"));
		TestTrue(TEXT("Fixture variable added"), FBlueprintEditorUtils::AddMemberVariable(m_Working.Get(), ADDED_VARIABLE, lType));
		AActor * const lDefaults = m_Working->GeneratedClass->GetDefaultObject<AActor>();
		constexpr float CHANGED_LIFESPAN = 8.0f;
		const float lOldLifespan = m_Revision->GeneratedClass->GetDefaultObject<AActor>()->InitialLifeSpan;
		lDefaults->InitialLifeSpan = CHANGED_LIFESPAN;

		const TArray<FBlueprintSettingChange> lSettings = BlueprintDiffModel::FindChangedSettings(m_Revision.Get(), m_Working.Get());
		TestTrue(TEXT("An added variable is in the settings diff"), lSettings.ContainsByPredicate([](const FBlueprintSettingChange & aChange)
		{
			return aChange.Label.ToString().Contains(TEXT("ReviewFlag"));
		}));
		if (!TestTrue(TEXT("Class default has old and working values"), lSettings.ContainsByPredicate(
			[lOldLifespan](const FBlueprintSettingChange & aChange)
			{
				return aChange.Label.ToString().Contains(TEXT("InitialLifeSpan"))
					&& aChange.RevisionValue.ToString().IsNumeric() && FCString::Atof(*aChange.RevisionValue.ToString()) == lOldLifespan
					&& FCString::Atof(*aChange.WorkingValue.ToString()) == CHANGED_LIFESPAN;
			})))
		{
			for (const FBlueprintSettingChange & lSetting : lSettings)
				AddInfo(FString::Printf(TEXT("%s: '%s' to '%s'"), *lSetting.Label.ToString(),
					*lSetting.RevisionValue.ToString(), *lSetting.WorkingValue.ToString()));
		}
		TestEqual(TEXT("No graph differences"), BlueprintDiffModel::FindChangedGraphs(m_Revision.Get(), m_Working.Get()).Num(), 0);
	});

	It("Shows readable member categories and reverts private metadata independently", [this]
	{
		if (!TestNotNull(TEXT("Revision Blueprint"), m_Revision.Get()) || !TestNotNull(TEXT("Working Blueprint"), m_Working.Get()))
			return;

		const FName lName(TEXT("ReviewFlag"));
		FEdGraphPinType lType;
		lType.PinCategory = UEdGraphSchema_K2::PC_Boolean;
		if (!TestTrue(TEXT("Revision variable added"), FBlueprintEditorUtils::AddMemberVariable(m_Revision.Get(), lName, lType))
			|| !TestTrue(TEXT("Working variable added"), FBlueprintEditorUtils::AddMemberVariable(m_Working.Get(), lName, lType)))
		{
			return;
		}

		const int32 lOldIndex = FBlueprintEditorUtils::FindNewVariableIndex(m_Revision.Get(), lName);
		const int32 lNewIndex = FBlueprintEditorUtils::FindNewVariableIndex(m_Working.Get(), lName);
		m_Revision->NewVariables[lOldIndex].Category = NSLOCTEXT("BlueprintDiffTest", "PreviousCategory", "Previous");
		m_Working->NewVariables[lNewIndex].Category = FText::FromString(TEXT("Folder|Nested"));
		FBlueprintEditorUtils::SetBlueprintVariableMetaData(m_Working.Get(), lName, nullptr, FBlueprintMetadata::MD_Private, TEXT("true"));
		FBlueprintEditorUtils::SetBlueprintVariableMetaData(m_Working.Get(), lName, nullptr, FBlueprintMetadata::MD_Tooltip, TEXT("Keep this tooltip"));

		const TArray<FBlueprintSettingChange> lChanges = BlueprintDiffModel::FindChangedSettings(m_Revision.Get(), m_Working.Get());
		const FBlueprintSettingTarget lCategoryTarget{ EBlueprintSettingKind::MemberProperty, lName,
			GET_MEMBER_NAME_CHECKED(FBPVariableDescription, Category) };
		const FBlueprintSettingTarget lPrivateTarget{ EBlueprintSettingKind::MemberMetadata, lName, FBlueprintMetadata::MD_Private };
		const FBlueprintSettingChange * const lCategory = lChanges.FindByPredicate(
			[&lCategoryTarget](const FBlueprintSettingChange & aChange) { return aChange.Target == lCategoryTarget; });
		const FBlueprintSettingChange * const lPrivate = lChanges.FindByPredicate(
			[&lPrivateTarget](const FBlueprintSettingChange & aChange) { return aChange.Target == lPrivateTarget; });
		if (TestNotNull(TEXT("Category diff present"), lCategory))
		{
			TestEqual(TEXT("Category shows both names"), lCategory->Label.ToString(),
				FString(TEXT("ReviewFlag · Category: Previous → Folder|Nested")));
			TestEqual(TEXT("Revision category is plain text"), lCategory->RevisionValue.ToString(), FString(TEXT("Previous")));
		}
		if (TestNotNull(TEXT("Private toggle present"), lPrivate))
		{
			TestEqual(TEXT("Privacy is shown as a boolean transition"), lPrivate->Label.ToString(),
				FString(TEXT("ReviewFlag · Private variable: false → true")));
		}
		TestFalse(TEXT("Serialized metadata array is omitted"), lChanges.ContainsByPredicate([](const FBlueprintSettingChange & aChange)
		{
			return aChange.Target.Kind == EBlueprintSettingKind::MemberProperty
				&& aChange.Target.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, MetaDataArray);
		}));

		FText lError;
		TestTrue(TEXT("Privacy can be reverted on its own"), BlueprintDiffModel::RevertSetting(m_Working.Get(), m_Revision.Get(), lPrivateTarget, lError));
		const FBPVariableDescription & lAfter = m_Working->NewVariables[lNewIndex];
		TestFalse(TEXT("Privacy reverts to absent"), lAfter.HasMetaData(FBlueprintMetadata::MD_Private));
		if (TestTrue(TEXT("Tooltip remains present"), lAfter.HasMetaData(FBlueprintMetadata::MD_Tooltip)))
			TestEqual(TEXT("Tooltip value is unchanged"), lAfter.GetMetaData(FBlueprintMetadata::MD_Tooltip), FString(TEXT("Keep this tooltip")));
		TestEqual(TEXT("Working category is unchanged"), lAfter.Category.ToString(), FString(TEXT("Folder|Nested")));
	});

	BeforeEach([this]
	{
		m_Revision.Reset(CreateFixtureBlueprint());
		m_Working.Reset(CreateFixtureBlueprint());
	});

	AfterEach([this]
	{
		if (m_Revision.IsValid())
			m_Revision->GetOutermost()->SetDirtyFlag(false);
		if (m_Working.IsValid())
			m_Working->GetOutermost()->SetDirtyFlag(false);
		m_Revision.Reset();
		m_Working.Reset();
	});
}

/** Checks the generated toolbar in a native Blueprint editor window. */
BEGIN_DEFINE_SPEC(FBlueprintDiffToolbarTests, "BlueprintDiffEdit.Toolbar",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
	void DoCheckDivider(SSplitter & aSplitter, const FVector2f & aSpace, bool aHorizontal);
END_DEFINE_SPEC(FBlueprintDiffToolbarTests)

void FBlueprintDiffToolbarTests::DoCheckDivider(SSplitter & aSplitter, const FVector2f & aSpace, bool aHorizontal)
{
	const FGeometry lGeometry = FGeometry::MakeRoot(aSpace, FSlateLayoutTransform());
	FArrangedChildren lBefore(EVisibility::All);
	aSplitter.OnArrangeChildren(lGeometry, lBefore);
	if (!TestEqual(TEXT("The divider separates two panes"), lBefore.Num(), 2))
		return;

	const FVector2f lFirstSize = lBefore[0].Geometry.GetLocalSize();
	const FVector2f lSecondSize = lBefore[1].Geometry.GetLocalSize();
	const FVector2f lFirstOrigin = lBefore[0].Geometry.GetAbsolutePosition();
	const FVector2f lSecondOrigin = lBefore[1].Geometry.GetAbsolutePosition();
	const FVector2f lHandle = aHorizontal
		? FVector2f((lFirstOrigin.X + lFirstSize.X + lSecondOrigin.X) * 0.5f, aSpace.Y * 0.5f)
		: FVector2f(aSpace.X * 0.5f, (lFirstOrigin.Y + lFirstSize.Y + lSecondOrigin.Y) * 0.5f);
	const FVector2f lDestination = lHandle + (aHorizontal ? FVector2f(64.0f, 0.0f) : FVector2f(0.0f, 64.0f));
	const TSet<FKey> lPressed{ EKeys::LeftMouseButton };
	const FPointerEvent lDown(0, lHandle, lHandle, lPressed, EKeys::LeftMouseButton, 0.0f, FModifierKeysState());
	const FPointerEvent lDrag(0, lDestination, lHandle, lPressed, EKeys::Invalid, 0.0f, FModifierKeysState());
	const FPointerEvent lUp(0, lDestination, lDestination, lPressed, EKeys::LeftMouseButton, 0.0f, FModifierKeysState());
	aSplitter.OnMouseMove(lGeometry, lDown);
	if (!TestTrue(TEXT("Mouse down on the divider captures a resize"), aSplitter.OnMouseButtonDown(lGeometry, lDown).IsEventHandled()))
		return;
	TestTrue(TEXT("The divider accepts the drag"), aSplitter.OnMouseMove(lGeometry, lDrag).IsEventHandled());
	TestTrue(TEXT("Releasing the divider ends the resize"), aSplitter.OnMouseButtonUp(lGeometry, lUp).IsEventHandled());

	FArrangedChildren lAfter(EVisibility::All);
	aSplitter.OnArrangeChildren(lGeometry, lAfter);
	if (TestEqual(TEXT("Both panes remain after resizing"), lAfter.Num(), 2))
	{
		const int lAxis = aHorizontal ? 0 : 1;
		TestTrue(TEXT("The first pane grows along the selected axis"), lAfter[0].Geometry.GetLocalSize()[lAxis] > lFirstSize[lAxis]);
		TestTrue(TEXT("The other pane shrinks along the selected axis"), lAfter[1].Geometry.GetLocalSize()[lAxis] < lSecondSize[lAxis]);
	}
}

void FBlueprintDiffToolbarTests::Define()
{
	It("Restores each Blueprint's own comparison row and working graph", [this]
	{
		const TStrongObjectPtr<UBlueprint> lRevision(CreateFixtureBlueprint());
		const TStrongObjectPtr<UBlueprint> lFirst(CreateFixtureBlueprint());
		const TStrongObjectPtr<UBlueprint> lOther(CreateFixtureBlueprint());
		ON_SCOPE_EXIT
		{
			for (UBlueprint * const lBlueprint : { lFirst.Get(), lOther.Get() })
			{
				const FString lKey = lBlueprint->GetPathName();
				GConfig->RemoveKey(TEXT("BlueprintDiffEdit.WorkingTab"), *lKey, GEditorPerProjectIni);
				GConfig->RemoveKey(TEXT("BlueprintDiffEdit.DiffTab"), *lKey, GEditorPerProjectIni);
				lBlueprint->GetOutermost()->SetDirtyFlag(false);
			}
			GConfig->Flush(false, GEditorPerProjectIni);
			lRevision->GetOutermost()->SetDirtyFlag(false);
		};

		const auto lAddFunction = [](UBlueprint * aBlueprint, const FName & aName)
		{
			UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(aBlueprint, aName,
				UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(aBlueprint, lGraph, true, nullptr);
			return lGraph;
		};
		UEdGraph * const lFirstAlpha = lAddFunction(lFirst.Get(), TEXT("AlphaAdded"));
		UEdGraph * const lFirstCalc = lAddFunction(lFirst.Get(), TEXT("Calculate"));
		UEdGraph * const lFirstTab = lAddFunction(lFirst.Get(), TEXT("UnchangedTab"));
		UEdGraph * const lOtherAlpha = lAddFunction(lOther.Get(), TEXT("AlphaAdded"));
		UEdGraph * const lOtherCalc = lAddFunction(lOther.Get(), TEXT("Calculate"));
		UEdGraph * const lOtherTab = lAddFunction(lOther.Get(), TEXT("UnchangedTab"));
		lAddFunction(lRevision.Get(), TEXT("UnchangedTab"));

		FBlueprintEditorModule & lModule = FModuleManager::LoadModuleChecked<FBlueprintEditorModule>("Kismet");
		const TSharedRef<IBlueprintEditor> lFirstEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lFirst.Get(), false);
		ON_SCOPE_EXIT { lFirstEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lFirstHost = lFirstEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("First native Blueprint editor tab"), lFirstHost.Get()))
			return;

		const auto lOpenDiff = [&](const TSharedRef<IBlueprintEditor> & aEditor, const TSharedRef<SDockTab> & aHost, UBlueprint * aBlueprint)
		{
			const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, aEditor, aHost, aBlueprint);
			aHost->SetContent(lDiff);
			lDiff->m_RevisionAsset.Reset(lRevision.Get());
			lDiff->DoRebuildGraphList();
			return lDiff;
		};
		const auto lSelect = [&](const TSharedRef<SBlueprintDiffEdit> & aDiff, const UEdGraph * aGraph)
		{
			const auto * lRow = aDiff->m_Graphs.FindByPredicate([aGraph](const auto & aRow)
			{
				return aRow->Root.Working.Get() == aGraph;
			});
			if (TestTrue(TEXT("The chosen graph has a comparison row"), lRow != nullptr))
				aDiff->m_GraphList->SetSelection(*lRow, ESelectInfo::OnMouseClick);
		};

		{
			const TSharedRef<SBlueprintDiffEdit> lFirstDiff = lOpenDiff(lFirstEditor, lFirstHost.ToSharedRef(), lFirst.Get());
			ON_SCOPE_EXIT { lFirstDiff->Close(); };
			lSelect(lFirstDiff, lFirstCalc);
			lFirstEditor->OpenGraphAndBringToFront(lFirstTab, false);
			lFirstDiff->Tick(FGeometry(), 0.0, 0.0f);
		}

		const TSharedRef<IBlueprintEditor> lOtherEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lOther.Get(), false);
		ON_SCOPE_EXIT { lOtherEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lOtherHost = lOtherEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Second native Blueprint editor tab"), lOtherHost.Get()))
			return;

		lOtherEditor->OpenGraphAndBringToFront(lOtherAlpha, false);
		{
			const TSharedRef<SBlueprintDiffEdit> lOtherDiff = lOpenDiff(lOtherEditor, lOtherHost.ToSharedRef(), lOther.Get());
			ON_SCOPE_EXIT { lOtherDiff->Close(); };
			TestTrue(TEXT("Opening a different Blueprint keeps its own native graph"), lOtherEditor->GetFocusedGraph() == lOtherAlpha);
			TestTrue(TEXT("Opening a different Blueprint selects its own comparison row"), lOtherDiff->m_SelectedGraph
				&& lOtherDiff->m_SelectedGraph->Root.Working.Get() == lOtherAlpha);
			lSelect(lOtherDiff, lOtherCalc);
			lOtherEditor->OpenGraphAndBringToFront(lOtherAlpha, false);
			lOtherDiff->Tick(FGeometry(), 0.0, 0.0f);
		}

		lFirstEditor->OpenGraphAndBringToFront(lFirstAlpha, false);
		lOtherEditor->OpenGraphAndBringToFront(lOtherTab, false);
		const TSharedRef<SBlueprintDiffEdit> lFirstReopened = lOpenDiff(lFirstEditor, lFirstHost.ToSharedRef(), lFirst.Get());
		ON_SCOPE_EXIT { lFirstReopened->Close(); };
		const TSharedRef<SBlueprintDiffEdit> lOtherReopened = lOpenDiff(lOtherEditor, lOtherHost.ToSharedRef(), lOther.Get());
		ON_SCOPE_EXIT { lOtherReopened->Close(); };
		TestTrue(TEXT("The first Blueprint restores its own graph"), lFirstEditor->GetFocusedGraph() == lFirstTab);
		TestTrue(TEXT("The first Blueprint restores its own comparison row"), lFirstReopened->m_SelectedGraph
			&& lFirstReopened->m_SelectedGraph->Root.Working.Get() == lFirstCalc);
		TestTrue(TEXT("The other Blueprint restores its own graph"), lOtherEditor->GetFocusedGraph() == lOtherAlpha);
		TestTrue(TEXT("The other Blueprint restores its own comparison row"), lOtherReopened->m_SelectedGraph
			&& lOtherReopened->m_SelectedGraph->Root.Working.Get() == lOtherAlpha);

		FConfigFile lOnDisk;
		lOnDisk.Read(GEditorPerProjectIni);
		FString lSaved;
		TestTrue(TEXT("The first Blueprint has its own persisted graph identifier"),
			lOnDisk.GetString(TEXT("BlueprintDiffEdit.WorkingTab"), *lFirst->GetPathName(), lSaved)
			&& lSaved == lFirstTab->GraphGuid.ToString(EGuidFormats::Digits));
		TestTrue(TEXT("The other Blueprint has its own persisted graph identifier"),
			lOnDisk.GetString(TEXT("BlueprintDiffEdit.WorkingTab"), *lOther->GetPathName(), lSaved)
			&& lSaved == lOtherAlpha->GraphGuid.ToString(EGuidFormats::Digits));
	});

	It("Shares the changed-files filter across comparisons", [this]
	{
		constexpr TCHAR SECTION[] = TEXT("BlueprintDiffEdit.Layout");
		constexpr TCHAR KEY[] = TEXT("ChangedFilesFilter");
		FString lOriginalFilter;
		const bool lHadFilter = GConfig->GetString(SECTION, KEY, lOriginalFilter, GEditorPerProjectIni);
		GConfig->RemoveKey(SECTION, KEY, GEditorPerProjectIni);
		ON_SCOPE_EXIT
		{
			if (lHadFilter)
				GConfig->SetString(SECTION, KEY, *lOriginalFilter, GEditorPerProjectIni);
			else
				GConfig->RemoveKey(SECTION, KEY, GEditorPerProjectIni);
			GConfig->Flush(false, GEditorPerProjectIni);
		};

		using EFilter = SBlueprintDiffChanges::EFilter;
		const TSharedRef<SBlueprintDiffChanges> lFirst = SNew(SBlueprintDiffChanges).Compact(true);
		const TSharedRef<SBlueprintDiffChanges> lOther = SNew(SBlueprintDiffChanges).Compact(true);
		lFirst->DoSelectFilter(EFilter::Staged);
		TestTrue(TEXT("An existing comparison receives the changed filter"), lOther->m_Filter == EFilter::Staged);

		const TSharedRef<SBlueprintDiffChanges> lReopened = SNew(SBlueprintDiffChanges).Compact(true);
		TestTrue(TEXT("A new comparison restores the changed filter"), lReopened->m_Filter == EFilter::Staged);
		lOther->DoSelectFilter(EFilter::Working);
		TestTrue(TEXT("The filter follows the latest selection across comparisons"), lFirst->m_Filter == EFilter::Working
			&& lReopened->m_Filter == EFilter::Working);
		FConfigFile lOnDisk;
		lOnDisk.Read(GEditorPerProjectIni);
		int32 lSaved = INDEX_NONE;
		TestTrue(TEXT("The shared filter was written to disk"),
			lOnDisk.GetInt(TEXT("BlueprintDiffEdit.Layout"), TEXT("ChangedFilesFilter"), lSaved)
			&& lSaved == static_cast<int32>(EFilter::Working));
	});

	It("Opens Widget Blueprint comparisons in Graph even for widget-only changes", [this]
	{
		const TStrongObjectPtr<UWidgetBlueprint> lRevision(CreateWidgetFixtureBlueprint(FText::FromString(TEXT("Old Caption"))));
		const TStrongObjectPtr<UWidgetBlueprint> lBlueprint(CreateWidgetFixtureBlueprint(FText::FromString(TEXT("Caption"))));
		const FString lKey = lBlueprint->GetPathName();
		ON_SCOPE_EXIT
		{
			GConfig->RemoveKey(TEXT("BlueprintDiffEdit.WorkingTab"), *lKey, GEditorPerProjectIni);
			GConfig->RemoveKey(TEXT("BlueprintDiffEdit.DiffTab"), *lKey, GEditorPerProjectIni);
			GConfig->Flush(false, GEditorPerProjectIni);
			lBlueprint->GetOutermost()->SetDirtyFlag(false);
			lRevision->GetOutermost()->SetDirtyFlag(false);
		};
		FKismetEditorUtilities::CompileBlueprint(lBlueprint.Get());
		const TSharedRef<FWidgetBlueprintEditor> lEditor = MakeShared<FWidgetBlueprintEditor>();
		lEditor->InitWidgetBlueprintEditor(EToolkitMode::Standalone, nullptr, { lBlueprint.Get() }, false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Native Widget Blueprint editor host"), lHost.Get()))
			return;

		lEditor->SetCurrentMode(TEXT("DesignerName"));
		{
			const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lBlueprint.Get());
			lHost->SetContent(lDiff);
			ON_SCOPE_EXIT { lDiff->Close(); };
			TestTrue(TEXT("Opening Diff & Edit from Designer opens Graph"), lEditor->GetCurrentMode() == TEXT("GraphName"));
			lDiff->m_RevisionAsset.Reset(lRevision.Get());
			lDiff->DoRebuildGraphList();
			TestTrue(TEXT("The widget-only diff selects the Widgets section"),
				lDiff->m_SelectedGraph && lDiff->m_SelectedGraph->Section == EBlueprintDiffSection::Widgets);
			TestTrue(TEXT("Loading the Widgets section keeps Graph open"), lEditor->GetCurrentMode() == TEXT("GraphName"));
			lEditor->SetCurrentMode(TEXT("DesignerName"));
		}

		const TSharedRef<SBlueprintDiffEdit> lReopened = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lBlueprint.Get());
		lHost->SetContent(lReopened);
		ON_SCOPE_EXIT { lReopened->Close(); };
		TestTrue(TEXT("Graph is the default when reopening Diff & Edit"), lEditor->GetCurrentMode() == TEXT("GraphName"));
	});

	It("Opens the function when only an authored collapsed subgraph changed", [this]
	{
		const TStrongObjectPtr<UBlueprint> lRevision(CreateFixtureBlueprint());
		const TStrongObjectPtr<UBlueprint> lWorking(CreateFixtureBlueprint());
		ON_SCOPE_EXIT
		{
			lRevision->GetOutermost()->SetDirtyFlag(false);
			lWorking->GetOutermost()->SetDirtyFlag(false);
		};

		const auto lMakeFunction = [](UBlueprint * aBlueprint)
		{
			UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(aBlueprint, TEXT("Calculate"),
				UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(aBlueprint, lGraph, true, nullptr);
			FGraphNodeCreator<UK2Node_Composite> lCreator(*lGraph);
			UK2Node_Composite * const lNode = lCreator.CreateNode();
			lCreator.Finalize();
			return lNode;
		};
		UK2Node_Composite * const lOldNode = lMakeFunction(lRevision.Get());
		UK2Node_Composite * const lNewNode = lMakeFunction(lWorking.Get());
		UEdGraph * const lOldFunction = lOldNode->GetGraph();
		UEdGraph * const lNewFunction = lNewNode->GetGraph();
		UEdGraph * const lOldChild = lOldNode->BoundGraph;
		UEdGraph * const lNewChild = lNewNode->BoundGraph;
		lNewNode->NodeGuid = lOldNode->NodeGuid;
		lNewChild->GraphGuid = lOldChild->GraphGuid;
		lNewChild->Nodes[0]->NodePosX += 200;

		FBlueprintEditorModule & lModule = FModuleManager::LoadModuleChecked<FBlueprintEditorModule>("Kismet");
		const TSharedRef<IBlueprintEditor> lEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lWorking.Get(), false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Native Blueprint editor tab"), lHost.Get()))
			return;

		const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lWorking.Get());
		lHost->SetContent(lDiff);
		ON_SCOPE_EXIT { lDiff->Close(); };
		lDiff->m_RevisionAsset.Reset(lRevision.Get());
		lDiff->DoRebuildGraphList();

		const auto * lRow = lDiff->m_Graphs.FindByPredicate([lNewFunction](const auto & aRow)
		{
			return aRow->Root.Working.Get() == lNewFunction;
		});
		if (!TestTrue(TEXT("A child-only change keeps its function visible in the list"),
			lRow && !(*lRow)->HasRootChanges && (*lRow)->ChangedChildren.Num() == 1))
		{
			return;
		}

		const auto lAssertFunction = [&]()
		{
			TestTrue(TEXT("The revision pane shows the revision function"), lDiff->m_DisplayedGraphs.Revision.Get() == lOldFunction);
			TestTrue(TEXT("The native editor opens the working function"), lEditor->GetFocusedGraph() == lNewFunction);
		};
		lDiff->m_GraphList->ClearSelection();
		lDiff->m_GraphList->SetSelection(*lRow, ESelectInfo::OnMouseClick);
		lAssertFunction();

		const auto * lNestedChange = lDiff->m_Changes.FindByPredicate([lNewChild](const auto & aChange)
		{
			return aChange->Graphs.Working.Get() == lNewChild;
		});
		if (!TestTrue(TEXT("The change list still contains the nested change"), lNestedChange != nullptr))
			return;
		lDiff->m_ChangeList->SetSelection(*lNestedChange, ESelectInfo::OnMouseClick);
		TestTrue(TEXT("Selecting the nested change shows its revision graph"), lDiff->m_DisplayedGraphs.Revision.Get() == lOldChild);
		TestTrue(TEXT("Selecting the nested change opens its working graph"), lEditor->GetFocusedGraph() == lNewChild);

		lDiff->m_GraphList->Private_OnItemClicked(*lRow);
		lAssertFunction();
	});

	It("Selects and reverts individual local-variable diff rows", [this]
	{
		const TStrongObjectPtr<UBlueprint> lRevision(CreateFixtureBlueprint());
		const TStrongObjectPtr<UBlueprint> lWorking(CreateFixtureBlueprint());
		ON_SCOPE_EXIT
		{
			lRevision->GetOutermost()->SetDirtyFlag(false);
			lWorking->GetOutermost()->SetDirtyFlag(false);
		};

		const auto lAddFunction = [](UBlueprint * aBlueprint, FName aName)
		{
			UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(aBlueprint, aName,
				UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(aBlueprint, lGraph, true, nullptr);
			return lGraph;
		};
		UEdGraph * const lOldFunction = lAddFunction(lRevision.Get(), TEXT("ChangedLocals"));
		UEdGraph * const lWorkingFunction = lAddFunction(lWorking.Get(), TEXT("ChangedLocals"));
		UEdGraph * const lOtherFunction = lAddFunction(lWorking.Get(), TEXT("OtherLocals"));

		const FName lBefore(TEXT("PreviousIndex"));
		const FName lAfter(TEXT("CurrentIndex"));
		const FName lRemoved(TEXT("RemovedIndex"));
		const FName lAdded(TEXT("AddedIndex"));
		FEdGraphPinType lInt;
		lInt.PinCategory = UEdGraphSchema_K2::PC_Int;
		if (!TestTrue(TEXT("Create fixture locals"),
			FBlueprintEditorUtils::AddLocalVariable(lRevision.Get(), lOldFunction, lBefore, lInt, TEXT("1"))
			&& FBlueprintEditorUtils::AddLocalVariable(lRevision.Get(), lOldFunction, lRemoved, lInt)
			&& FBlueprintEditorUtils::AddLocalVariable(lWorking.Get(), lWorkingFunction, lAfter, lInt, TEXT("2"))
			&& FBlueprintEditorUtils::AddLocalVariable(lWorking.Get(), lWorkingFunction, lAdded, lInt)
			&& FBlueprintEditorUtils::AddLocalVariable(lWorking.Get(), lOtherFunction, lAfter, lInt)))
		{
			return;
		}
		const FGuid lRenamedGuid = FBlueprintEditorUtils::FindLocalVariable(lRevision.Get(), lOldFunction, lBefore)->VarGuid;
		const FGuid lRemovedGuid = FBlueprintEditorUtils::FindLocalVariable(lRevision.Get(), lOldFunction, lRemoved)->VarGuid;
		FBlueprintEditorUtils::FindLocalVariable(lWorking.Get(), lWorkingFunction, lAfter)->VarGuid = lRenamedGuid;
		FGraphNodeCreator<UK2Node_Composite> lCompositeCreator(*lWorkingFunction);
		UK2Node_Composite * const lComposite = lCompositeCreator.CreateNode();
		lCompositeCreator.Finalize();
		FGraphNodeCreator<UK2Node_VariableGet> lGetterCreator(*lComposite->BoundGraph);
		UK2Node_VariableGet * const lGetter = lGetterCreator.CreateNode();
		lGetter->VariableReference.SetLocalMember(lAfter, lWorkingFunction->GetName(), lRenamedGuid);
		lGetterCreator.Finalize();
		FGraphNodeCreator<UK2Node_Knot> lKnotCreator(*lComposite->BoundGraph);
		UK2Node_Knot * const lKnot = lKnotCreator.CreateNode();
		lKnotCreator.Finalize();
		if (!TestTrue(TEXT("Connect the getter inside the collapsed graph"),
			lComposite->BoundGraph->GetSchema()->TryCreateConnection(lGetter->GetValuePin(), lKnot->GetInputPin())))
		{
			return;
		}

		FKismetEditorUtilities::CompileBlueprint(lRevision.Get());
		FKismetEditorUtilities::CompileBlueprint(lWorking.Get());

		FBlueprintEditorModule & lModule = FModuleManager::LoadModuleChecked<FBlueprintEditorModule>("Kismet");
		const TSharedRef<IBlueprintEditor> lEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lWorking.Get(), false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Native Blueprint editor tab"), lHost.Get()))
			return;

		const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lWorking.Get());
		lHost->SetContent(lDiff);
		ON_SCOPE_EXIT { lDiff->Close(); };
		lDiff->m_RevisionAsset.Reset(lRevision.Get());
		lDiff->DoRebuildGraphList();

		const auto * lFunctionRow = lDiff->m_Graphs.FindByPredicate([lWorkingFunction](const auto & aRow)
		{
			return aRow->Root.Working.Get() == lWorkingFunction;
		});
		if (!TestNotNull(TEXT("Changed function diff row"), lFunctionRow))
			return;
		lDiff->m_GraphList->SetSelection(*lFunctionRow, ESelectInfo::OnMouseClick);
		const TSharedPtr<SMyBlueprint> lMyBlueprint = static_cast<FBlueprintEditor &>(*lEditor).GetMyBlueprintWidget();
		if (!TestNotNull(TEXT("Native My Blueprint panel"), lMyBlueprint.Get()))
			return;

		const auto lClick = [&](const TCHAR * aLabel)
		{
			const auto * lFound = lDiff->m_Changes.FindByPredicate([aLabel](const auto & aRow)
			{
				return aRow->Label.ToString().Contains(aLabel);
			});
			if (!TestNotNull(aLabel, lFound))
				return TSharedPtr<FBlueprintDiffChange>();
			const auto lRow = *lFound;
			lDiff->m_ChangeList->SetSelection(lRow, ESelectInfo::OnMouseClick);
			lDiff->m_ChangeList->Private_OnItemClicked(lRow);
			return lRow;
		};
		const auto lSelectedLocal = [&]()
		{
			const auto * const lSelected = lMyBlueprint->SelectionAsLocalVar();
			return lSelected ? lSelected->GetVariableName() : NAME_None;
		};

		const auto lRenameRow = lClick(TEXT("Rename local variable"));
		if (TestTrue(TEXT("Rename row is present"), lRenameRow.IsValid()))
		{
			TestEqual(TEXT("Rename label shows both names in the arrow format"), lRenameRow->Label.ToString(),
				FString(TEXT("Rename local variable: PreviousIndex -> CurrentIndex")));
		}
		TestEqual(TEXT("Rename selects the working name"), lSelectedLocal(), lAfter);
		lEditor->OpenGraphAndBringToFront(lOtherFunction, false);
		lClick(TEXT("Rename local variable"));
		TestTrue(TEXT("Clicking the same row again opens the owning function"), lEditor->GetFocusedGraph() == lWorkingFunction);
		TestEqual(TEXT("The local is selected in the owning function"), lSelectedLocal(), lAfter);
		lClick(TEXT("changed default value"));
		TestEqual(TEXT("Default diff selects the working local"), lSelectedLocal(), lAfter);
		lClick(TEXT("<< AddedIndex >> added"));
		TestEqual(TEXT("Addition selects the new local"), lSelectedLocal(), lAdded);
		lClick(TEXT("<< RemovedIndex >> removed"));
		TestEqual(TEXT("Removal preserves the existing My Blueprint selection"), lSelectedLocal(), lAdded);

		const auto lRevert = [&](const TCHAR * aLabel)
		{
			const auto lRow = lClick(aLabel);
			if (!lRow || !TestTrue(TEXT("Selected row has a revert context menu"), lDiff->DoBuildChangeMenu().IsValid()))
				return false;
			lDiff->DoRevertChange(lRow, lRevision.Get());
			return true;
		};
		const auto lFindLocal = [&](FName aName)
		{
			return FBlueprintEditorUtils::FindLocalVariable(lWorking.Get(), lWorkingFunction, aName);
		};

		if (!lRevert(TEXT("Rename local variable")))
			return;
		const FBPVariableDescription * const lRenamed = lFindLocal(lBefore);
		if (!TestNotNull(TEXT("Previous name is restored"), lRenamed))
			return;
		TestEqual(TEXT("The local keeps its identity"), lRenamed->VarGuid, lRenamedGuid);
		TestEqual(TEXT("The unrelated working default is preserved"), lRenamed->DefaultValue, FString(TEXT("2")));
		TestEqual(TEXT("The nested getter references the restored name"), lGetter->GetVarName(), lBefore);
		TestTrue(TEXT("The nested getter's connection is preserved"), lGetter->GetValuePin()->LinkedTo.Contains(lKnot->GetInputPin()));
		TestTrue(TEXT("The same name in another scope is untouched"),
			FBlueprintEditorUtils::FindLocalVariable(lWorking.Get(), lOtherFunction, lAfter) != nullptr);
		TestFalse(TEXT("The rename row disappears from the current diff"), lDiff->m_Changes.ContainsByPredicate([](const auto & aRow)
		{
			return aRow->Label.ToString().Contains(TEXT("Rename local variable"));
		}));

		GEditor->UndoTransaction();
		TestNotNull(TEXT("Undo restores the working name"), lFindLocal(lAfter));
		TestEqual(TEXT("Undo restores the getter reference"), lGetter->GetVarName(), lAfter);
		lDiff->DoRebuildGraphList();

		if (!lRevert(TEXT("changed default value")))
			return;
		const FBPVariableDescription * const lDefault = lFindLocal(lAfter);
		if (!TestNotNull(TEXT("Default rollback preserves the working name"), lDefault))
			return;
		TestEqual(TEXT("Default rollback restores only the old value"), lDefault->DefaultValue, FString(TEXT("1")));
		if (!lRevert(TEXT("<< AddedIndex >> added")))
			return;
		TestNull(TEXT("Added local is removed"), lFindLocal(lAdded));
		if (!lRevert(TEXT("<< RemovedIndex >> removed")))
			return;
		const FBPVariableDescription * const lRestored = lFindLocal(lRemoved);
		if (TestNotNull(TEXT("Removed local is restored"), lRestored))
			TestEqual(TEXT("Restoration preserves its original identity"), lRestored->VarGuid, lRemovedGuid);
	});

	It("Repairs safe local-variable dependencies and locates blocking wires", [this]
	{
		const TStrongObjectPtr<UBlueprint> lRevision(CreateFixtureBlueprint());
		const TStrongObjectPtr<UBlueprint> lWorking(CreateFixtureBlueprint());
		ON_SCOPE_EXIT
		{
			lRevision->GetOutermost()->SetDirtyFlag(false);
			lWorking->GetOutermost()->SetDirtyFlag(false);
		};
		const FName lFunctionName(TEXT("RevertDependencies"));
		const auto lAddFunction = [&](UBlueprint * aBlueprint)
		{
			UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(aBlueprint, lFunctionName,
				UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(aBlueprint, lGraph, true, nullptr);
			return lGraph;
		};
		UEdGraph * const lRevisionGraph = lAddFunction(lRevision.Get());
		UEdGraph * const lWorkingGraph = lAddFunction(lWorking.Get());
		const FBlueprintGraphPair lGraphs{ lRevisionGraph, lWorkingGraph };
		const FName lCompatible(TEXT("WidenOnWire"));
		const FName lBlocked(TEXT("IncompatibleWire"));
		const FName lUnused(TEXT("UnusedAddition"));
		FEdGraphPinType lInt, lInt64, lVector;
		lInt.PinCategory = UEdGraphSchema_K2::PC_Int;
		lInt64.PinCategory = UEdGraphSchema_K2::PC_Int64;
		lVector.PinCategory = UEdGraphSchema_K2::PC_Struct;
		lVector.PinSubCategoryObject = TBaseStructure<FVector>::Get();
		if (!TestTrue(TEXT("Create typed local variable fixtures"),
			FBlueprintEditorUtils::AddLocalVariable(lRevision.Get(), lRevisionGraph, lCompatible, lInt)
			&& FBlueprintEditorUtils::AddLocalVariable(lRevision.Get(), lRevisionGraph, lBlocked, lVector)
			&& FBlueprintEditorUtils::AddLocalVariable(lWorking.Get(), lWorkingGraph, lCompatible, lInt64)
			&& FBlueprintEditorUtils::AddLocalVariable(lWorking.Get(), lWorkingGraph, lBlocked, lInt64)
			&& FBlueprintEditorUtils::AddLocalVariable(lWorking.Get(), lWorkingGraph, lUnused, lInt64)))
			return;

		const auto lWorkingLocal = [&](FName aName)
		{
			return FBlueprintEditorUtils::FindLocalVariable(lWorking.Get(), lWorkingGraph, aName);
		};
		for (const FName lName : { lCompatible, lBlocked })
			lWorkingLocal(lName)->VarGuid = FBlueprintEditorUtils::FindLocalVariable(lRevision.Get(), lRevisionGraph, lName)->VarGuid;
		const auto lAddGetter = [&](FName aName)
		{
			FGraphNodeCreator<UK2Node_VariableGet> lCreator(*lWorkingGraph);
			UK2Node_VariableGet * const lGetter = lCreator.CreateNode();
			lGetter->VariableReference.SetLocalMember(aName, lWorkingGraph->GetName(), lWorkingLocal(aName)->VarGuid);
			lCreator.Finalize();
			return lGetter;
		};

		UK2Node_VariableGet * const lSuccessGetter = lAddGetter(lCompatible);
		UK2Node_VariableGet * const lBlockedGetter = lAddGetter(lBlocked);
		UK2Node_VariableGet * const lUnusedGetter = lAddGetter(lUnused);
		const auto lConnectGetter = [&](UK2Node_VariableGet & aGetter)
		{
			FGraphNodeCreator<UK2Node_Knot> lCreator(*lWorkingGraph);
			UK2Node_Knot * const lKnot = lCreator.CreateNode();
			lCreator.Finalize();
			return lWorkingGraph->GetSchema()->TryCreateConnection(aGetter.GetValuePin(), lKnot->GetInputPin()) ? lKnot : nullptr;
		};
		UK2Node_Knot * const lSuccessKnot = lConnectGetter(*lSuccessGetter);
		UK2Node_Knot * const lBlockedKnot = lConnectGetter(*lBlockedGetter);
		if (!TestNotNull(TEXT("Compatible getter is wired"), lSuccessKnot)
			|| !TestNotNull(TEXT("Blocked getter is wired"), lBlockedKnot))
			return;

		const FName lType = GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType);
		TArray<FBlueprintRevertIssue> lIssues;
		FText lError;
		const auto lRevertType = [&](FName aVariable)
		{
			return BlueprintDiffModel::RevertLocalVariable(lWorking.Get(), lRevision.Get(), lGraphs,
				{ lWorkingLocal(aVariable)->VarGuid, lType, EDiffType::MODIFICATION }, lError, lIssues);
		};
		if (!TestTrue(TEXT("Revert inserts an engine widening conversion"), lRevertType(lCompatible)))
			return;
		TestTrue(TEXT("No conflicts for the widening conversion"), lIssues.IsEmpty());
		TestEqual(TEXT("The local and its getter now use the historical type"), lWorkingLocal(lCompatible)->VarType.PinCategory, lInt.PinCategory);
		TestEqual(TEXT("The getter has the historical pin type"), lSuccessGetter->GetValuePin()->PinType.PinCategory, lInt.PinCategory);
		const auto & lOutputLinks = lSuccessGetter->GetValuePin()->LinkedTo;
		const auto & lInputLinks = lSuccessKnot->GetInputPin()->LinkedTo;
		if (TestEqual(TEXT("One outgoing wire"), lOutputLinks.Num(), 1) && TestEqual(TEXT("One incoming wire"), lInputLinks.Num(), 1))
		{
			UEdGraphNode * const lConversion = lOutputLinks[0]->GetOwningNode();
			TestTrue(TEXT("The cast joins the changed getter and original consumer"),
				lConversion->IsA<UK2Node_CallFunction>() && lInputLinks[0]->GetOwningNode() == lConversion);
		}

		GEditor->UndoTransaction();
		TestEqual(TEXT("Undo restores the old working type"), lWorkingLocal(lCompatible)->VarType.PinCategory, lInt64.PinCategory);
		TestTrue(TEXT("Undo restores the original wire"), lSuccessGetter->GetValuePin()->LinkedTo.Contains(lSuccessKnot->GetInputPin()));

		TestFalse(TEXT("An incompatible wire blocks the complete action"), lRevertType(lBlocked));
		if (TestEqual(TEXT("One actionable conflict"), lIssues.Num(), 1))
		{
			TestTrue(TEXT("The conflict links to its consumer node"), lIssues[0].Node.Get() == lBlockedKnot);
			TestTrue(TEXT("The report contains the function, pin and suggested fix"),
				lIssues[0].Description.ToString().Contains(lFunctionName.ToString())
				&& lIssues[0].Description.ToString().Contains(lBlockedKnot->GetInputPin()->PinName.ToString())
				&& lIssues[0].Description.ToString().Contains(TEXT("explicit conversion")));
		}
		TestEqual(TEXT("Blocked revert preserves the variable type"), lWorkingLocal(lBlocked)->VarType.PinCategory, lInt64.PinCategory);
		TestTrue(TEXT("Blocked revert preserves the wire"), lBlockedGetter->GetValuePin()->LinkedTo.Contains(lBlockedKnot->GetInputPin()));

		TestTrue(TEXT("Removing an added local also removes its isolated getter"),
			BlueprintDiffModel::RevertLocalVariable(lWorking.Get(), lRevision.Get(), lGraphs,
				{ lWorkingLocal(lUnused)->VarGuid, NAME_None, EDiffType::ADDITION }, lError, lIssues));
		TestNull(TEXT("Added declaration was removed"), lWorkingLocal(lUnused));
		TestFalse(TEXT("Its isolated getter was removed"), lWorkingGraph->Nodes.Contains(lUnusedGetter));
		TestTrue(TEXT("Other graph nodes remain"), lWorkingGraph->Nodes.Contains(lBlockedGetter));
	});

	It("Reverts graph rows and preserves unrelated Blueprint edits", [this]
	{
		const TStrongObjectPtr<UBlueprint> lRevision(CreateFixtureBlueprint());
		const TStrongObjectPtr<UBlueprint> lWorking(CreateFixtureBlueprint());
		ON_SCOPE_EXIT
		{
			lRevision->GetOutermost()->SetDirtyFlag(false);
			lWorking->GetOutermost()->SetDirtyFlag(false);
		};
		const auto lAddFunction = [](UBlueprint * aBlueprint)
		{
			UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(aBlueprint, TEXT("RevertRows"),
				UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(aBlueprint, lGraph, true, nullptr);
			return lGraph;
		};
		UEdGraph * const lOldGraph = lAddFunction(lRevision.Get());
		UEdGraph * const lWorkingGraph = lAddFunction(lWorking.Get());
		const FBlueprintGraphPair lPair{ lOldGraph, lWorkingGraph };
		auto * const lOldEntry = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lOldGraph));
		auto * const lEntry = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lWorkingGraph));
		lEntry->NodeGuid = lOldEntry->NodeGuid;
		lOldEntry->MetaData.Category = FText::FromString(TEXT("Previous Category"));
		lEntry->MetaData.Category = FText::FromString(TEXT("Working Category"));
		lEntry->MetaData.ToolTip = FText::FromString(TEXT("Keep this description"));
		lOldEntry->SetExtraFlags((lOldEntry->GetExtraFlags() & ~FUNC_AccessSpecifiers) | FUNC_Public);
		lEntry->SetExtraFlags((lEntry->GetExtraFlags() & ~FUNC_AccessSpecifiers) | FUNC_Private);

		const auto lAddBranch = [](UEdGraph & aGraph)
		{
			FGraphNodeCreator<UK2Node_IfThenElse> lCreator(aGraph);
			auto * const lNode = lCreator.CreateNode();
			lCreator.Finalize();
			return lNode;
		};
		UK2Node_IfThenElse * const lOldBranch = lAddBranch(*lOldGraph);
		UK2Node_IfThenElse * const lBranch = lAddBranch(*lWorkingGraph);
		lBranch->NodeGuid = lOldBranch->NodeGuid;
		lOldBranch->NodePosX = 120;
		lBranch->NodePosX = 320;
		lOldBranch->NodeComment = TEXT("Previous note");
		lBranch->NodeComment = TEXT("Working note");
		lOldBranch->GetConditionPin()->DefaultValue = TEXT("true");
		lBranch->GetConditionPin()->DefaultValue = TEXT("false");
		UK2Node_IfThenElse * const lDeleted = lAddBranch(*lOldGraph);
		UK2Node_IfThenElse * const lAdded = lAddBranch(*lWorkingGraph);
		const FGuid lDeletedGuid = lDeleted->NodeGuid;

		UEdGraphPin * const lOldOutput = lOldEntry->FindPinChecked(UEdGraphSchema_K2::PN_Then, EGPD_Output);
		UEdGraphPin * const lOutput = lEntry->FindPinChecked(UEdGraphSchema_K2::PN_Then, EGPD_Output);
		const auto lTryRevert = [&](EBlueprintGraphRevertKind aKind, FName aMember, const FGuid & aNode)
		{
			FBlueprintGraphDiffs lCache;
			const auto & lDiffs = BlueprintDiffModel::GetGraphDifferences(lPair, lCache);
			const FBlueprintNodeDifference * const lDiff = lDiffs.FindByPredicate([&](const auto & aDiff)
			{
				const UEdGraphNode * const lOwner = aDiff.WorkingNode.IsValid() ? aDiff.WorkingNode.Get() : aDiff.RevisionNode.Get();
				return aDiff.Revert.Kind == aKind && aDiff.Revert.Member == aMember && lOwner && lOwner->NodeGuid == aNode;
			});
			if (!TestNotNull(TEXT("Diff contains a typed row for this action"), lDiff))
				return false;
			FText lError;
			TArray<FBlueprintRevertIssue> lIssues;
			const bool lReverted = BlueprintDiffModel::RevertGraphChange(lWorking.Get(), lRevision.Get(), lPair,
				lDiff->RevisionNode.IsValid() ? lDiff->RevisionNode->NodeGuid : FGuid(),
				lDiff->WorkingNode.IsValid() ? lDiff->WorkingNode->NodeGuid : FGuid(), lDiff->Revert, lError, lIssues);
			if (!lReverted)
			{
				AddError(lError.ToString());
				for (const FBlueprintRevertIssue & lIssue : lIssues)
					AddError(lIssue.Description.ToString());
			}
			return TestTrue(TEXT("Selected row reverts"), lReverted);
		};
		using EKind = EBlueprintGraphRevertKind;
		if (!lTryRevert(EKind::Position, NAME_None, lBranch->NodeGuid))
			return;
		TestEqual(TEXT("Restored horizontal position"), lBranch->NodePosX, 120);
		TestEqual(TEXT("Unrelated comment preserved"), lBranch->NodeComment, FString(TEXT("Working note")));
		GEditor->UndoTransaction();
		TestEqual(TEXT("Undo restores working position"), lBranch->NodePosX, 320);

		if (!lTryRevert(EKind::Comment, NAME_None, lBranch->NodeGuid)
			|| !lTryRevert(EKind::PinDefault, NAME_None, lBranch->NodeGuid))
			return;
		TestEqual(TEXT("Restored annotation"), lBranch->NodeComment, FString(TEXT("Previous note")));
		TestEqual(TEXT("Restored Boolean pin value"), lBranch->GetConditionPin()->DefaultValue, FString(TEXT("true")));

		lOutput->MakeLinkTo(lBranch->GetExecPin());
		if (!lTryRevert(EKind::Link, NAME_None, lEntry->NodeGuid))
			return;
		TestTrue(TEXT("Only the added wire is removed"), lOutput->LinkedTo.IsEmpty());
		lOldOutput->MakeLinkTo(lOldBranch->GetExecPin());
		if (!lTryRevert(EKind::Link, NAME_None, lEntry->NodeGuid))
			return;
		TestTrue(TEXT("Historical wire is restored"), lOutput->LinkedTo.Contains(lBranch->GetExecPin()));

		FEdGraphPinType lBoolean;
		lBoolean.PinCategory = UEdGraphSchema_K2::PC_Boolean;
		const FName lFirstParameter(TEXT("FirstPredicate"));
		const FName lSecondParameter(TEXT("SecondPredicate"));
		UEdGraphPin * const lOldFirst = lOldEntry->CreateUserDefinedPin(lFirstParameter, lBoolean, EGPD_Output);
		lOldEntry->CreateUserDefinedPin(lSecondParameter, lBoolean, EGPD_Output);
		UEdGraphPin * const lFirst = lEntry->CreateUserDefinedPin(lFirstParameter, lBoolean, EGPD_Output);
		UEdGraphPin * const lSecond = lEntry->CreateUserDefinedPin(lSecondParameter, lBoolean, EGPD_Output);
		lOldFirst->MakeLinkTo(lOldBranch->GetConditionPin());
		lSecond->MakeLinkTo(lBranch->GetConditionPin());
		FBlueprintGraphDiffs lWireCache;
		const auto & lWireDiffs = BlueprintDiffModel::GetGraphDifferences(lPair, lWireCache);
		const auto * lConflictingWire = lWireDiffs.FindByPredicate([lFirst](const auto & aDiff)
		{
			return aDiff.Revert.Kind == EBlueprintGraphRevertKind::Link && aDiff.Revert.WorkingPin == lFirst->PinId;
		});
		if (!TestNotNull(TEXT("Missing wire has a selected row"), lConflictingWire))
			return;
		FText lConflict;
		TArray<FBlueprintRevertIssue> lIssues;
		TestFalse(TEXT("Restoring a wire cannot overwrite another selected input"),
			BlueprintDiffModel::RevertGraphChange(lWorking.Get(), lRevision.Get(), lPair, lOldEntry->NodeGuid, lEntry->NodeGuid,
				lConflictingWire->Revert, lConflict, lIssues));
		TestTrue(TEXT("Conflict points to the occupied node and keeps its working wire"),
			!lIssues.IsEmpty() && lIssues[0].Node.Get() == lBranch && lSecond->LinkedTo.Contains(lBranch->GetConditionPin()));

		FEdGraphPinType lInteger;
		lInteger.PinCategory = UEdGraphSchema_K2::PC_Int;
		const FName lParameter(TEXT("Count"));
		lOldEntry->CreateUserDefinedPin(lParameter, lInteger, EGPD_Output);
		lEntry->CreateUserDefinedPin(lParameter, lInteger, EGPD_Output);
		lOldEntry->UserDefinedPins.Last()->PinDefaultValue = TEXT("3");
		lEntry->UserDefinedPins.Last()->PinDefaultValue = TEXT("7");
		if (!lTryRevert(EKind::ParameterDefault, lParameter, lEntry->NodeGuid))
			return;
		TestEqual(TEXT("The native parameter default is restored"), lEntry->UserDefinedPins.Last()->PinDefaultValue, FString(TEXT("3")));

		// Native matching may pair two same-class nodes without a common GUID. Give the
		// added and removed nodes different classes so each has a one-sided row.
		lAdded->DestroyNode();
		FGraphNodeCreator<UK2Node_Knot> lKnotCreator(*lWorkingGraph);
		UK2Node_Knot * const lKnot = lKnotCreator.CreateNode();
		lKnotCreator.Finalize();
		if (!lTryRevert(EKind::AddedNode, NAME_None, lKnot->NodeGuid)
			|| !lTryRevert(EKind::RemovedNode, NAME_None, lDeletedGuid))
			return;
		TestFalse(TEXT("Added node can be removed"), lWorkingGraph->Nodes.Contains(lKnot));
		TestTrue(TEXT("Restored node retains original identity"), lWorkingGraph->Nodes.ContainsByPredicate([&](const UEdGraphNode * aNode)
		{
			return aNode->NodeGuid == lDeletedGuid;
		}));

		if (!lTryRevert(EKind::FunctionMetadata, TEXT("Category"), lEntry->NodeGuid)
			|| !lTryRevert(EKind::FunctionFlags, NAME_None, lEntry->NodeGuid))
			return;
		TestEqual(TEXT("Function category restored"), lEntry->MetaData.Category.ToString(), FString(TEXT("Previous Category")));
		TestEqual(TEXT("Unrelated description remains"), lEntry->MetaData.ToolTip.ToString(), FString(TEXT("Keep this description")));
		TestTrue(TEXT("Function access restored"), (lEntry->GetExtraFlags() & FUNC_Public) != 0);

		const auto lAddMath = [](UEdGraph & aGraph, const TCHAR * aFormula)
		{
			FGraphNodeCreator<UK2Node_MathExpression> lCreator(aGraph);
			auto * const lMath = lCreator.CreateNode();
			lCreator.Finalize();
			lMath->OnRenameNode(aFormula);
			return lMath;
		};
		UK2Node_MathExpression * const lOldMath = lAddMath(*lOldGraph, TEXT("a + 11"));
		UK2Node_MathExpression * const lMath = lAddMath(*lWorkingGraph, TEXT("a + 22"));
		lMath->NodeGuid = lOldMath->NodeGuid;
		UEdGraphPin * const lMathInput = lMath->FindPin(TEXT("a"), EGPD_Input);
		if (!TestNotNull(TEXT("Math Expression input"), lMathInput))
			return;
		const FName lMathParameter(TEXT("Operand"));
		lEntry->CreateUserDefinedPin(lMathParameter, lMathInput->PinType, EGPD_Output)->MakeLinkTo(lMathInput);
		if (lTryRevert(EKind::MathExpression, NAME_None, lMath->NodeGuid))
		{
			TestEqual(TEXT("Historical Math Expression restored"), lMath->Expression, lOldMath->Expression);
			UEdGraphPin * const lRestoredInput = lMath->FindPin(TEXT("a"), EGPD_Input);
			TestTrue(TEXT("Restoring a formula keeps its independent input connection"),
				lRestoredInput && lRestoredInput->LinkedTo.Contains(lEntry->FindPin(lMathParameter, EGPD_Output)));
		}
	});

	It("Selects functions in My Blueprint and shows changed flags and metadata", [this]
	{
		const TStrongObjectPtr<UBlueprint> lRevision(CreateFixtureBlueprint());
		const TStrongObjectPtr<UBlueprint> lWorking(CreateFixtureBlueprint());
		ON_SCOPE_EXIT
		{
			lRevision->GetOutermost()->SetDirtyFlag(false);
			lWorking->GetOutermost()->SetDirtyFlag(false);
		};

		const auto lAddFunction = [](UBlueprint * aBlueprint, const FName & aName)
		{
			UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(aBlueprint, aName,
				UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(aBlueprint, lGraph, true, nullptr);
			return lGraph;
		};
		UEdGraph * const lOldCategory = lAddFunction(lRevision.Get(), TEXT("CategoryOnly"));
		UEdGraph * const lWorkingCategory = lAddFunction(lWorking.Get(), TEXT("CategoryOnly"));
		UEdGraph * const lOldFlags = lAddFunction(lRevision.Get(), TEXT("FlagsOnly"));
		UEdGraph * const lWorkingFlags = lAddFunction(lWorking.Get(), TEXT("FlagsOnly"));
		FBlueprintEditorUtils::GetGraphFunctionMetaData(lOldCategory)->Category = FText::FromString(TEXT("Before|Tools"));
		FBlueprintEditorUtils::GetGraphFunctionMetaData(lWorkingCategory)->Category = FText::FromString(TEXT("After|Tools"));
		UK2Node_FunctionEntry * const lBefore = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lOldFlags));
		UK2Node_FunctionEntry * const lAfter = CastChecked<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lWorkingFlags));
		lBefore->SetExtraFlags((lBefore->GetExtraFlags() & ~FUNC_AccessSpecifiers) | FUNC_Private);
		lAfter->SetExtraFlags((lAfter->GetExtraFlags() & ~FUNC_AccessSpecifiers) | FUNC_Protected | FUNC_Const);

		FBlueprintEditorModule & lModule = FModuleManager::LoadModuleChecked<FBlueprintEditorModule>("Kismet");
		const TSharedRef<IBlueprintEditor> lEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lWorking.Get(), false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Native Blueprint editor tab"), lHost.Get()))
			return;
		const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lWorking.Get());
		lHost->SetContent(lDiff);
		ON_SCOPE_EXIT { lDiff->Close(); };
		lDiff->m_RevisionAsset.Reset(lRevision.Get());
		lDiff->DoRebuildGraphList();

		const auto * lCategoryRow = lDiff->m_Graphs.FindByPredicate([lWorkingCategory](const auto & aRow)
		{
			return aRow->Root.Working.Get() == lWorkingCategory;
		});
		const auto * lFlagsRow = lDiff->m_Graphs.FindByPredicate([lWorkingFlags](const auto & aRow)
		{
			return aRow->Root.Working.Get() == lWorkingFlags;
		});
		const TSharedPtr<SMyBlueprint> lMyBlueprint = static_cast<FBlueprintEditor &>(*lEditor).GetMyBlueprintWidget();
		if (!TestTrue(TEXT("Settings-only functions appear in the diff"), lCategoryRow && lFlagsRow)
			|| !TestNotNull(TEXT("Native My Blueprint panel"), lMyBlueprint.Get()))
			return;

		const auto lHasSummary = [&](const TCHAR * aLabel, const TCHAR * aBefore, const TCHAR * aAfter)
		{
			return lDiff->m_Changes.ContainsByPredicate([&](const auto & aChange)
			{
				const FString lLabel = aChange->Label.ToString();
				return lLabel.Contains(aLabel) && lLabel.Contains(aBefore) && lLabel.Contains(aAfter);
			});
		};
		const auto lSelectedFunction = [&]() -> UEdGraph *
		{
			const FEdGraphSchemaAction_K2Graph * const lSelection = lMyBlueprint->SelectionAsGraph();
			return lSelection ? lSelection->EdGraph : nullptr;
		};

		lDiff->m_GraphList->SetSelection(*lFlagsRow, ESelectInfo::OnNavigation);
		TestTrue(TEXT("Keyboard selection highlights the matching native function"), lSelectedFunction() == lWorkingFlags);
		TestTrue(TEXT("Access specifier shows old and new names"), lHasSummary(TEXT("Access specifier"), TEXT("Private"), TEXT("Protected")));
		TestTrue(TEXT("Const shows old and new states"), lHasSummary(TEXT("Const"), TEXT("Off"), TEXT("On")));
		TestEqual(TEXT("Only the two specific flag rows are shown"), lDiff->m_Changes.Num(), 2);

		lDiff->m_GraphList->Private_OnItemClicked(*lCategoryRow);
		lDiff->m_GraphList->SetSelection(*lCategoryRow, ESelectInfo::OnMouseClick);
		TestTrue(TEXT("Click highlights the function in its native category"), lSelectedFunction() == lWorkingCategory);
		TestTrue(TEXT("Click still opens the native graph"), lEditor->GetFocusedGraph() == lWorkingCategory);
		TestTrue(TEXT("The category row shows both paths"), lHasSummary(TEXT("Category"), TEXT("Before|Tools"), TEXT("After|Tools")));
		TestEqual(TEXT("The category change replaces the generic metadata row"), lDiff->m_Changes.Num(), 1);
		lMyBlueprint->SelectItemByName(lWorkingFlags->GetFName(), ESelectInfo::OnMouseClick, NodeSectionID::FUNCTION);
		lDiff->m_GraphList->Private_OnItemClicked(*lCategoryRow);
		TestTrue(TEXT("Clicking the same row restores native selection"), lSelectedFunction() == lWorkingCategory);

		FKismetUserDeclaredFunctionMetadata & lOldMetadata = *FBlueprintEditorUtils::GetGraphFunctionMetaData(lOldCategory);
		FKismetUserDeclaredFunctionMetadata & lNewMetadata = *FBlueprintEditorUtils::GetGraphFunctionMetaData(lWorkingCategory);
		lOldMetadata.ToolTip = FText::FromString(TEXT("Original description"));
		lNewMetadata.ToolTip = FText::FromString(TEXT("Changed description"));
		lOldMetadata.Keywords = FText::FromString(TEXT("scan"));
		lNewMetadata.Keywords = FText::FromString(TEXT("scan target"));
		lNewMetadata.CompactNodeTitle = FText::FromString(TEXT("New Title"));
		lNewMetadata.InstanceTitleColor = FLinearColor::Red;
		lNewMetadata.bIsDeprecated = true;
		lNewMetadata.DeprecationMessage = TEXT("Use the replacement");
		lNewMetadata.bCallInEditor = true;
		lNewMetadata.bThreadSafe = true;
		lNewMetadata.bIsUnsafeDuringActorConstruction = true;
		lNewMetadata.SetMetaData(FBlueprintMetadata::MD_FieldNotify, FString());
		lOldMetadata.SetMetaData(TEXT("ChangedKey"), FString(TEXT("Before")));
		lNewMetadata.SetMetaData(TEXT("ChangedKey"), FString(TEXT("before")));
		lOldMetadata.SetMetaData(TEXT("RemovedKey"), FString(TEXT("Removed value")));
		lNewMetadata.SetMetaData(TEXT("AddedKey"), FString());
		lNewMetadata.HasLatentFunctions = lOldMetadata.HasLatentFunctions == 1 ? 0 : 1;
		lDiff->DoRebuildGraphList();
		TestTrue(TEXT("The category remains when another metadata property changes"),
			lHasSummary(TEXT("Category"), TEXT("Before|Tools"), TEXT("After|Tools")));
		TestTrue(TEXT("Description shows both values"), lHasSummary(TEXT("Description"), TEXT("Original description"), TEXT("Changed description")));
		TestTrue(TEXT("Keywords show the previous and current text"), lHasSummary(TEXT("Keywords"), TEXT("scan"), TEXT("scan target")));
		TestTrue(TEXT("Compact title can change from empty"), lHasSummary(TEXT("Compact Node Title"), TEXT("(empty)"), TEXT("New Title")));
		TestTrue(TEXT("The title color shows both values"), lHasSummary(TEXT("Instance Title Color"), TEXT("G=1.000000"), TEXT("G=0.000000")));
		TestTrue(TEXT("Deprecated state shows both values"), lHasSummary(TEXT("Deprecated"), TEXT("Off"), TEXT("On")));
		TestTrue(TEXT("Deprecation message shows its text"), lHasSummary(TEXT("Deprecation Message"), TEXT("(empty)"), TEXT("Use the replacement")));
		TestTrue(TEXT("Call in Editor shows both states"), lHasSummary(TEXT("Call in Editor"), TEXT("Off"), TEXT("On")));
		TestTrue(TEXT("Thread Safe shows both states"), lHasSummary(TEXT("Thread Safe"), TEXT("Off"), TEXT("On")));
		TestTrue(TEXT("Actor construction safety shows both states"), lHasSummary(TEXT("Unsafe During Actor Construction"), TEXT("Off"), TEXT("On")));
		TestTrue(TEXT("Field Notify is shown as a toggle"), lHasSummary(TEXT("Field Notify"), TEXT("Off"), TEXT("On")));
		TestTrue(TEXT("Case-only custom metadata changes appear"), lHasSummary(TEXT("ChangedKey"), TEXT("Before → before"), TEXT("ChangedKey")));
		TestTrue(TEXT("Removed metadata shows the old value"), lHasSummary(TEXT("RemovedKey"), TEXT("Removed value"), TEXT("Not set")));
		TestTrue(TEXT("An empty metadata entry differs from a missing one"), lHasSummary(TEXT("AddedKey"), TEXT("Not set"), TEXT("(empty)")));
		TestEqual(TEXT("Only the fourteen specific metadata changes are shown"), lDiff->m_Changes.Num(), 14);
	});

	It("Selects native Blueprint members and edits or reverts their diff settings", [this]
	{
		const TStrongObjectPtr<UBlueprint> lRevision(CreateFixtureBlueprint());
		const TStrongObjectPtr<UBlueprint> lWorking(CreateFixtureBlueprint());
		ON_SCOPE_EXIT
		{
			lRevision->GetOutermost()->SetDirtyFlag(false);
			lWorking->GetOutermost()->SetDirtyFlag(false);
		};

		const FName lVariable(TEXT("RotationSpeed"));
		const FName lAddedVariable(TEXT("AddedSpeed"));
		const FName lRemovedVariable(TEXT("RemovedSpeed"));
		const FName lDispatcher(TEXT("OnRotationChanged"));
		const FName lOldParam(TEXT("PreviousSpeed"));
		FEdGraphPinType lNumber;
		lNumber.PinCategory = UEdGraphSchema_K2::PC_Real;
		lNumber.PinSubCategory = UEdGraphSchema_K2::PC_Double;
		FEdGraphPinType lDelegateType;
		lDelegateType.PinCategory = UEdGraphSchema_K2::PC_MCDelegate;
		for (UBlueprint * const lBlueprint : { lRevision.Get(), lWorking.Get() })
		{
			const bool lOld = lBlueprint == lRevision.Get();
			if (!TestTrue(TEXT("Test members created"), FBlueprintEditorUtils::AddMemberVariable(lBlueprint, lVariable, lNumber,
				lOld ? TEXT("1.25") : TEXT("2.5")) && FBlueprintEditorUtils::AddMemberVariable(lBlueprint, lDispatcher, lDelegateType)
				&& FBlueprintEditorUtils::AddMemberVariable(lBlueprint, lOld ? lRemovedVariable : lAddedVariable, lNumber, TEXT("6.5"))))
				return;
			UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(lBlueprint, lDispatcher,
				UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			const UEdGraphSchema_K2 * const lSchema = GetDefault<UEdGraphSchema_K2>();
			lGraph->bEditable = false;
			lSchema->CreateDefaultNodesForGraph(*lGraph);
			lSchema->CreateFunctionGraphTerminators(*lGraph, static_cast<UClass *>(nullptr));
			lSchema->AddExtraFunctionFlags(lGraph, FUNC_BlueprintCallable | FUNC_BlueprintEvent | FUNC_Public);
			lSchema->MarkFunctionEntryAsEditable(lGraph, true);
			TArray<UK2Node_FunctionEntry *> lEntries;
			lGraph->GetNodesOfClass(lEntries);
			lEntries[0]->CreateUserDefinedPin(lOld ? lOldParam : FName(TEXT("CurrentSpeed")), lNumber, EGPD_Output);
			lBlueprint->DelegateSignatureGraphs.Add(lGraph);
			FKismetEditorUtilities::CompileBlueprint(lBlueprint);
		}

		FBlueprintEditorModule & lModule = FModuleManager::LoadModuleChecked<FBlueprintEditorModule>("Kismet");
		const TSharedRef<IBlueprintEditor> lEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lWorking.Get(), false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Blueprint editor tab"), lHost.Get()))
			return;
		const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lWorking.Get());
		lHost->SetContent(lDiff);
		ON_SCOPE_EXIT { lDiff->Close(); };
		lDiff->m_RevisionAsset.Reset(lRevision.Get());
		lDiff->DoRebuildGraphList();
		const TSharedPtr<SMyBlueprint> lMyBlueprint = static_cast<FBlueprintEditor &>(*lEditor).GetMyBlueprintWidget();
		if (!TestNotNull(TEXT("Native My Blueprint panel"), lMyBlueprint.Get()))
			return;

		const auto lSelect = [&](EBlueprintSettingKind aKind, FName aName)
		{
			const auto * lFound = lDiff->m_Changes.FindByPredicate([&](const auto & aChange)
			{
				return aChange->Setting.Kind == aKind && aChange->Setting.Member == aName;
			});
			const auto lRow = lFound ? *lFound : TSharedPtr<FBlueprintDiffChange>();
			if (lRow)
			{
				lDiff->m_ChangeList->SetSelection(lRow, ESelectInfo::OnMouseClick);
				lDiff->m_ChangeList->Private_OnItemClicked(lRow);
			}
			return lRow;
		};
		const auto lDefaultRow = lSelect(EBlueprintSettingKind::ClassDefault, lVariable);
		if (!TestTrue(TEXT("Default row and inline property editor"), lDefaultRow.IsValid() && lDiff->m_SingleSettingEditor.IsValid()))
			return;
		TestTrue(TEXT("Clicking the row selects the variable in the real editor"),
			lMyBlueprint->SelectionAsVar() && lMyBlueprint->SelectionAsVar()->GetVariableName() == lVariable);
		const TSharedPtr<IPropertyHandle> lInline = lDiff->m_SingleSettingEditor->GetPropertyHandle();
		if (!TestTrue(TEXT("The inline editor can write the current value"), lInline && lInline->SetValue(3.75) == FPropertyAccess::Success))
			return;
		const auto lCurrentDefault = [&](FName aName)
		{
			const UObject * const lCDO = DiffUtils::GetCDO(lWorking.Get());
			const FDoubleProperty * const lProperty = FindFProperty<FDoubleProperty>(lCDO->GetClass(), aName);
			return lProperty ? lProperty->GetPropertyValue_InContainer(lCDO) : -1.0;
		};
		TestEqual(TEXT("The real Blueprint CDO receives the edit"), lCurrentDefault(lVariable), 3.75);
		TestTrue(TEXT("The setting row has a context menu"), lDiff->DoBuildChangeMenu().IsValid());
		lDiff->DoRevertChange(lDefaultRow, lRevision.Get());
		TestEqual(TEXT("Revert restores the selected revision default"), lCurrentDefault(lVariable), 1.25);
		GEditor->UndoTransaction();
		TestEqual(TEXT("Undo restores the user edit"), lCurrentDefault(lVariable), 3.75);
		lDiff->DoRebuildGraphList();

		const auto lSignatureRow = lSelect(EBlueprintSettingKind::DispatcherSignature, lDispatcher);
		if (!TestTrue(TEXT("The dispatcher signature appears in Settings"), lSignatureRow.IsValid()))
			return;
		TestTrue(TEXT("Clicking the row selects the native event dispatcher"), lMyBlueprint->SelectionAsDelegate()
			&& lMyBlueprint->SelectionAsDelegate()->GetDelegateName() == lDispatcher);
		lDiff->DoRevertChange(lSignatureRow, lRevision.Get());
		TArray<UK2Node_FunctionEntry *> lEntries;
		BlueprintDiffModel::FindDispatcherSignature(lWorking.Get(), lDispatcher)->GetNodesOfClass(lEntries);
		TestTrue(TEXT("The dispatcher retains the revision parameter"), lEntries.Num() == 1 && lEntries[0]->FindPin(lOldParam));
		TestEqual(TEXT("Reverting the dispatcher preserves the edited variable"), lCurrentDefault(lVariable), 3.75);

		const auto lAddedRow = lSelect(EBlueprintSettingKind::ClassDefault, lAddedVariable);
		if (!TestTrue(TEXT("A default with no revision value still has a diff row"), lAddedRow.IsValid()))
			return;
		TestTrue(TEXT("An added variable is selected in My Blueprint"),
			lMyBlueprint->SelectionAsVar() && lMyBlueprint->SelectionAsVar()->GetVariableName() == lAddedVariable);
		lDiff->DoRevertChange(lAddedRow, lRevision.Get());
		TestEqual(TEXT("Reverting an unused added variable removes the declaration"),
			FBlueprintEditorUtils::FindNewVariableIndex(lWorking.Get(), lAddedVariable), INDEX_NONE);
		TestEqual(TEXT("Reverting the declaration also clears its compiled default"), lCurrentDefault(lAddedVariable), -1.0);

		const auto lRemovedRow = lSelect(EBlueprintSettingKind::Member, lRemovedVariable);
		if (!TestTrue(TEXT("A removed variable has a diff row"), lRemovedRow.IsValid()))
			return;
		TestEqual(TEXT("Removing a variable produces only one row for that member"),
			lDiff->m_Changes.FilterByPredicate([&](const auto & aChange)
			{
				return aChange->Setting.Member == lRemovedVariable;
			}).Num(), 1);
		TestTrue(TEXT("The removal remains visible in the diff list"), lRemovedRow->Label.ToString().Contains(TEXT("Removed variable")));
		TestTrue(TEXT("The removed member uses Unreal's red diff color"),
			lRemovedRow->Color == FAppStyle::Get().GetSlateColor("SourceControl.Diff.SubtractionColor"));
		lDiff->DoRevertChange(lRemovedRow, lRevision.Get());
		TestTrue(TEXT("Revert restores the missing declaration"),
			FBlueprintEditorUtils::FindNewVariableIndex(lWorking.Get(), lRemovedVariable) != INDEX_NONE);
		TestEqual(TEXT("Revert restores the old variable's default"), lCurrentDefault(lRemovedVariable), 6.5);
		TestEqual(TEXT("Other values stay edited"), lCurrentDefault(lVariable), 3.75);
	});

	It("Compares a Widget Blueprint beside its native Designer", [this]
	{
		const TStrongObjectPtr<UWidgetBlueprint> lRevision(CreateWidgetFixtureBlueprint(FText::FromString(TEXT("Before"))));
		const TStrongObjectPtr<UWidgetBlueprint> lWorking(CreateWidgetFixtureBlueprint(FText::FromString(TEXT("After"))));
		ON_SCOPE_EXIT
		{
			lRevision->GetOutermost()->SetDirtyFlag(false);
			lWorking->GetOutermost()->SetDirtyFlag(false);
		};
		FKismetEditorUtilities::CompileBlueprint(lWorking.Get());
		const TSharedRef<FWidgetBlueprintEditor> lEditor = MakeShared<FWidgetBlueprintEditor>();
		lEditor->InitWidgetBlueprintEditor(EToolkitMode::Standalone, nullptr, { lWorking.Get() }, false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };

		UBlueprintEditorToolMenuContext * const lContext = NewObject<UBlueprintEditorToolMenuContext>();
		lContext->BlueprintEditor = lEditor;
		FToolMenuContext lMenuContext;
		lMenuContext.AddObject(lContext);
		for (const FName lMode : { FName(TEXT("DesignerName")), FName(TEXT("GraphName")) })
		{
			FName lParent;
			const UToolMenu * const lMenu = UToolMenus::Get()->GenerateMenu(lEditor->GetToolMenuToolbarNameForMode(lMode, lParent), lMenuContext);
			TestTrue(TEXT("Widget editor mode has a Diff & Edit toolbar button"), lMenu && lMenu->Sections.ContainsByPredicate(
				[](const FToolMenuSection & aSection) { return aSection.FindEntry("BlueprintDiffEditToolbarButton") != nullptr; }));
		}

		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Native Widget Blueprint editor host"), lHost.Get()))
			return;
		const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lWorking.Get());
		lHost->SetContent(lDiff);
		ON_SCOPE_EXIT { lDiff->Close(); };
		lDiff->DoApplyRevision(lRevision->GetOutermost(), FString(), FBlueprintDiffCommit(), nullptr);
		if (!TestTrue(TEXT("Widgets section selected"), lDiff->m_SelectedGraph
			&& lDiff->m_SelectedGraph->Section == EBlueprintDiffSection::Widgets)
			|| !TestTrue(TEXT("Widget differences use the shared settings pane"),
				lDiff->m_SettingComparison && lDiff->m_ActiveSetting
				&& lDiff->m_ActiveSetting->RevisionValue.ToString().Contains(TEXT("Before"))
				&& lDiff->m_ActiveSetting->WorkingValue.ToString().Contains(TEXT("After"))))
		{
			return;
		}
		UUserWidget * const lPreview = lDiff->m_RevisionWidgetInstance.Get();
		if (!TestTrue(TEXT("The historical layout is rendered as a native design-time widget"),
			lPreview && lPreview->GetClass() == lRevision->GeneratedClass && lPreview->IsDesignTime()
			&& lPreview->GetCachedWidget().IsValid()))
			return;
		const UTextBlock * const lOldText = lPreview->WidgetTree->FindWidget<UTextBlock>(TEXT("Caption"));
		TestTrue(TEXT("The preview shows the historical caption"), lOldText && lOldText->GetText().ToString() == TEXT("Before"));
		lDiff->DoFocusChange(lDiff->m_Changes[0], ESelectInfo::Direct);
		TestTrue(TEXT("Selecting a change reuses the native preview"), lDiff->m_RevisionWidgetInstance.Get() == lPreview);
		lDiff->m_ChangeList->Private_OnItemClicked(lDiff->m_Changes[0]);
		TestEqual(TEXT("The right-hand editor is in Designer"), lEditor->GetCurrentMode(), FName(TEXT("DesignerName")));

		UTextBlock * const lText = lWorking->WidgetTree->FindWidget<UTextBlock>(TEXT("Caption"));
		TestTrue(TEXT("Selecting the widget diff selects the working widget"), lEditor->GetSelectedWidgets().Contains(
			lEditor->GetReferenceFromTemplate(lText)));

		const TStrongObjectPtr<UWidgetBlueprint> lEarlier(CreateWidgetFixtureBlueprint(FText::FromString(TEXT("Earlier"))));
		ON_SCOPE_EXIT { lEarlier->GetOutermost()->SetDirtyFlag(false); };
		const TWeakPtr<SWidget> lPreviewSlate = lPreview->GetCachedWidget();
		lDiff->DoApplyRevision(lEarlier->GetOutermost(), FString(), FBlueprintDiffCommit(), nullptr);
		const UUserWidget * const lEarlierPreview = lDiff->m_RevisionWidgetInstance.Get();
		const auto * const lEarlierText = lEarlierPreview ? lEarlierPreview->WidgetTree->FindWidget<UTextBlock>(TEXT("Caption")) : nullptr;
		TestTrue(TEXT("Switching revisions replaces the preview with the earlier layout"),
			lEarlierPreview && lEarlierPreview != lPreview && lEarlierText && lEarlierText->GetText().ToString() == TEXT("Earlier"));
		TestFalse(TEXT("Switching revisions releases the previous Slate widget"), lPreviewSlate.IsValid());

		lText->SetText(FText::FromString(TEXT("Earlier")));
		lDiff->DoRebuildGraphList();
		TestTrue(TEXT("Changing the working widget removes the resolved differences"), lDiff->m_Widgets.IsEmpty());
		TestFalse(TEXT("Leaving the resolved Widgets section releases the preview"), lDiff->m_RevisionWidgetInstance.IsValid());
	});

	It("Compares inherited Widget Blueprint slot values", [this]
	{
		const TStrongObjectPtr<UWidgetBlueprint> lParent(CreateWidgetFixtureBlueprint(FText::FromString(TEXT("Parent"))));
		const FName SLOT_NAME(TEXT("InheritedSlot"));
		UNamedSlot * const lSlot = lParent->WidgetTree->ConstructWidget<UNamedSlot>(UNamedSlot::StaticClass(), SLOT_NAME);
		CastChecked<UCanvasPanel>(lParent->WidgetTree->RootWidget)->AddChildToCanvas(lSlot);
		FKismetEditorUtilities::CompileBlueprint(lParent.Get());

		const FText OLD_TEXT = FText::FromString(TEXT("Historical slot content"));
		const TStrongObjectPtr<UWidgetBlueprint> lRevision(CreateWidgetFixtureBlueprint(OLD_TEXT, lParent->GeneratedClass));
		const TStrongObjectPtr<UWidgetBlueprint> lWorking(CreateWidgetFixtureBlueprint(
			FText::FromString(TEXT("Working slot content")), lParent->GeneratedClass));
		ON_SCOPE_EXIT
		{
			for (UWidgetBlueprint * lBlueprint : { lParent.Get(), lRevision.Get(), lWorking.Get() })
				lBlueprint->GetOutermost()->SetDirtyFlag(false);
		};
		for (UWidgetBlueprint * lBlueprint : { lRevision.Get(), lWorking.Get() })
		{
			UTextBlock * const lCaption = lBlueprint->WidgetTree->FindWidget<UTextBlock>(TEXT("Caption"));
			lCaption->RemoveFromParent();
			lCaption->Rename(TEXT("SlotCaption"), lBlueprint->WidgetTree);
			lBlueprint->WidgetTree->RootWidget = nullptr;
			lBlueprint->WidgetTree->SetContentForSlot(SLOT_NAME, lCaption);
			FKismetEditorUtilities::CompileBlueprint(lBlueprint);
		}
		const TSharedRef<FWidgetBlueprintEditor> lEditor = MakeShared<FWidgetBlueprintEditor>();
		lEditor->InitWidgetBlueprintEditor(EToolkitMode::Standalone, nullptr, { lWorking.Get() }, false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Native Widget Blueprint editor host"), lHost.Get()))
			return;

		const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lWorking.Get());
		lHost->SetContent(lDiff);
		ON_SCOPE_EXIT { lDiff->Close(); };
		lDiff->m_RevisionAsset.Reset(lRevision.Get());
		lDiff->DoRebuildGraphList();
		const auto * lWidgetsRow = lDiff->m_Graphs.FindByPredicate([](const auto & aRow)
		{
			return aRow->Section == EBlueprintDiffSection::Widgets;
		});
		if (!TestTrue(TEXT("Inherited widget differences have a Widgets row"), lWidgetsRow != nullptr))
			return;
		lDiff->m_GraphList->SetSelection(*lWidgetsRow, ESelectInfo::OnNavigation);
		TestTrue(TEXT("The shared comparison shows the selected slot values"), lDiff->m_SettingComparison
			&& lDiff->m_ActiveSetting && lDiff->m_ActiveSetting->WorkingWidget == TEXT("SlotCaption")
			&& lDiff->m_ActiveSetting->RevisionValue.ToString().Contains(OLD_TEXT.ToString())
			&& lDiff->m_ActiveSetting->WorkingValue.ToString().Contains(TEXT("Working slot content")));
		const UUserWidget * const lPreview = lDiff->m_RevisionWidgetInstance.Get();
		const auto * const lPreviewSlot = lPreview ? lPreview->WidgetTree->FindWidget<UNamedSlot>(SLOT_NAME) : nullptr;
		const auto * const lPreviewText = lPreviewSlot ? Cast<UTextBlock>(lPreviewSlot->GetContent()) : nullptr;
		TestTrue(TEXT("Native preview renders the revision's inherited named slot"), lPreviewText && lPreviewText->GetText().EqualTo(OLD_TEXT));
		TestNull(TEXT("Comparing the override keeps the parent template intact"), lSlot->GetContent());
	});

	It("Loads a serialized Git revision before full history and saves a reverted function", [this]
	{
		const FString lFixture = TEXT("BlueprintDiffEditAutomation_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
		const FString lRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / lFixture);
		IFileManager::Get().MakeDirectory(*lRoot, true);
		ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*lRoot, false, true); };

		const FString lPackageName = TEXT("/Game/") + lFixture + TEXT("/BP_RealRevision");
		const FString lFile = lRoot / TEXT("BP_RealRevision.uasset");
		UPackage * const lPackage = CreatePackage(*lPackageName);
		const TStrongObjectPtr<UBlueprint> lWorking(FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), lPackage,
			TEXT("BP_RealRevision"), BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), NAME_None));
		if (!TestNotNull(TEXT("Serializable Blueprint"), lWorking.Get()))
			return;
		ON_SCOPE_EXIT { lPackage->SetDirtyFlag(false); };

		const FName FUNCTION_NAME(TEXT("RevertMe"));
		UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(lWorking.Get(), FUNCTION_NAME,
			UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
		FBlueprintEditorUtils::AddFunctionGraph<UClass>(lWorking.Get(), lGraph, true, nullptr);
		FGraphNodeCreator<UK2Node_IfThenElse> lCreator(*lGraph);
		UK2Node_IfThenElse * const lOldBranch = lCreator.CreateNode();
		lCreator.Finalize();
		lOldBranch->NodePosX = 1234;
		const FName lSelfArray(TEXT("SelfReferences"));
		FEdGraphPinType lSelfType;
		lSelfType.PinCategory = UEdGraphSchema_K2::PC_Object;
		lSelfType.PinSubCategoryObject = lWorking->GeneratedClass.Get();
		lSelfType.ContainerType = EPinContainerType::Array;
		if (!TestTrue(TEXT("Self-reference array added"), FBlueprintEditorUtils::AddMemberVariable(lWorking.Get(), lSelfArray, lSelfType)))
			return;
		if (!TestTrue(TEXT("Local self-reference array added"),
			FBlueprintEditorUtils::AddLocalVariable(lWorking.Get(), lGraph, TEXT("LocalSelfReferences"), lSelfType)))
			return;
		FKismetEditorUtilities::CompileBlueprint(lWorking.Get());
		FSavePackageArgs lSaveArgs;
		lSaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
		if (!TestTrue(TEXT("Historical Blueprint package written"), UPackage::SavePackage(lPackage, lWorking.Get(), *lFile, lSaveArgs)))
			return;

		const auto lGit = [this, &lRoot](const TCHAR * aArgs)
		{
			const FString lArgs = FString::Printf(TEXT("-C \"%s\" -c core.hooksPath=.git/no-hooks -c user.name=Automation -c user.email=diff@example.invalid -c commit.gpgsign=false %s"), *lRoot, aArgs);
			int32 lExitCode = INDEX_NONE;
			FString lOut, lErr;
			const bool lOk = FPlatformProcess::ExecProcess(*BlueprintDiffGit::GetExecutable(), *lArgs, &lExitCode, &lOut, &lErr)
				&& lExitCode == 0;
			if (!lOk)
				AddError(lErr);
			return lOk;
		};
		if (!lGit(TEXT("init --initial-branch=master")) || !lGit(TEXT("add -- BP_RealRevision.uasset"))
			|| !lGit(TEXT("commit -m Before")))
			return;

		lGraph->RemoveNode(lOldBranch);
		FKismetEditorUtilities::CompileBlueprint(lWorking.Get());
		if (!TestTrue(TEXT("Edited working Blueprint is saved"), UPackage::SavePackage(lPackage, lWorking.Get(), *lFile, lSaveArgs)))
			return;
		const FString lSourceFile = lRoot / TEXT("A_Stage.cpp");
		if (!TestTrue(TEXT("Untracked C++ file created"), FFileHelper::SaveStringToFile(TEXT("int Value = 1;\n"), *lSourceFile)))
			return;

		const TSharedPtr<SDockTab> lChangesTab = FGlobalTabmanager::Get()->TryInvokeTab(FName(TEXT("BlueprintDiffEdit.GitChanges")));
		if (!TestNotNull(TEXT("Registered Git Changes tab"), lChangesTab.Get()))
			return;
		ON_SCOPE_EXIT { lChangesTab->RequestCloseTab(); };
		if (!TestEqual(TEXT("The tab uses the shared file browser"), lChangesTab->GetContent()->GetType(), FName(TEXT("SBlueprintDiffChanges"))))
			return;
		const TSharedRef<SBlueprintDiffChanges> lRegisteredBrowser = StaticCastSharedRef<SBlueprintDiffChanges>(lChangesTab->GetContent());

		const TSharedRef<SBlueprintDiffChanges> lFileBrowser = SNew(SBlueprintDiffChanges).ContextFilename(lFile);
		TestTrue(TEXT("Standalone file list has a sidebar splitter"), lFileBrowser->m_FilterSplitter.IsValid());
		constexpr TCHAR lFilterSection[] = TEXT("BlueprintDiffEdit.Layout");
		constexpr TCHAR lFilterWidth[] = TEXT("GitChangesFiltersWidth");
		constexpr TCHAR lFilterVisible[] = TEXT("GitChangesFiltersVisible");
		FString lOriginalWidth, lOriginalVisible;
		const bool lHadWidth = GConfig->GetString(lFilterSection, lFilterWidth, lOriginalWidth, GEditorPerProjectIni);
		const bool lHadVisible = GConfig->GetString(lFilterSection, lFilterVisible, lOriginalVisible, GEditorPerProjectIni);
		ON_SCOPE_EXIT
		{
			if (lHadWidth)
				GConfig->SetString(lFilterSection, lFilterWidth, *lOriginalWidth, GEditorPerProjectIni);
			else
				GConfig->RemoveKey(lFilterSection, lFilterWidth, GEditorPerProjectIni);
			if (lHadVisible)
				GConfig->SetString(lFilterSection, lFilterVisible, *lOriginalVisible, GEditorPerProjectIni);
			else
				GConfig->RemoveKey(lFilterSection, lFilterVisible, GEditorPerProjectIni);
			GConfig->Flush(false, GEditorPerProjectIni);
		};
		lFileBrowser->m_ShowFilters = true;
		lFileBrowser->m_FilterSplitter->SlotAt(0).SetSizeValue(0.31f);
		lFileBrowser->m_FilterSplitter->SlotAt(1).SetSizeValue(0.69f);
		lFileBrowser->DoSaveFilterWidth();
		lFileBrowser->DoToggleFilters();
		const TSharedRef<SBlueprintDiffChanges> lReopenedBrowser = SNew(SBlueprintDiffChanges).ContextFilename(lFile);
		TestFalse(TEXT("The sidebar stays hidden on reopen"), lReopenedBrowser->m_ShowFilters);
		TestTrue(TEXT("Sidebar width is remembered while hidden"),
			FMath::IsNearlyEqual(lReopenedBrowser->m_FilterSplitter->SlotAt(0).GetSizeValue(), 0.31f));
		if (!TestTrue(TEXT("The actual list reads the Git working tree"), lFileBrowser->m_Request.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lFileBrowser->Tick(FGeometry(), 0.0, 0.0f);
		if (!TestEqual(TEXT("The asset and source file both appear"), lFileBrowser->m_VisibleFiles.Num(), 2))
		{
			AddInfo(lFileBrowser->DoGetStatus().ToString());
			return;
		}
		const auto lFileRow = lFileBrowser->m_VisibleFiles[0];
		const auto lSourceRow = lFileBrowser->m_VisibleFiles[1];
		TestTrue(TEXT("Assets appear before source even when the source path sorts first"),
			FPaths::IsSamePath(lFileRow->Filename, lFile) && FPaths::IsSamePath(lSourceRow->Filename, lSourceFile));
		TestTrue(TEXT("The divider is on the first C++ row"), lFileBrowser->GetDividerVisibility(lSourceRow).IsVisible()
			&& lFileBrowser->GetDividerVisibility(lFileRow) == EVisibility::Collapsed);
		lFileBrowser->m_Search = TEXT("A_Stage");
		lFileBrowser->DoFilter();
		TestTrue(TEXT("Search leaves one file and no divider"), lFileBrowser->m_VisibleFiles.Num() == 1
			&& lFileBrowser->GetDividerVisibility(lSourceRow) == EVisibility::Collapsed);
		lFileBrowser->m_Search.Reset();
		lFileBrowser->DoFilter();

		const TSharedRef<SButton> lStage = lFileBrowser->DoBuildStageButton(lSourceRow);
		const FKeyEvent lAccept(EKeys::Enter, FModifierKeysState(), 0, false, 0, 0);
		TestTrue(TEXT("Untracked source exposes its stage button"), lStage->GetVisibility().IsVisible());
		lStage->OnKeyDown(FGeometry(), lAccept);
		TestTrue(TEXT("Activating the button handles the event"), lStage->OnKeyUp(FGeometry(), lAccept).IsEventHandled());
		if (!TestTrue(TEXT("The inline button stages the file"), lFileBrowser->m_StageRequest.IsValid()
			&& lFileBrowser->m_StageRequest.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lFileBrowser->Tick(FGeometry(), 0.0, 0.0f);
		if (lFileBrowser->m_Request.IsValid())
		{
			if (!TestTrue(TEXT("Git status refreshes after staging"), lFileBrowser->m_Request.WaitFor(FTimespan::FromSeconds(12))))
				return;
			lFileBrowser->Tick(FGeometry(), 0.0, 0.0f);
		}
		const auto * lStaged = lFileBrowser->m_VisibleFiles.FindByPredicate([&lSourceFile](const auto & aFile)
		{
			return FPaths::IsSamePath(aFile->Filename, lSourceFile);
		});
		if (!TestTrue(TEXT("Git confirms the source is staged without remaining working changes"), lStaged
			&& (*lStaged)->IsStaged() && !(*lStaged)->IsWorking()))
			return;
		TestTrue(TEXT("The button disappears when there is nothing left to stage"),
			lFileBrowser->DoBuildStageButton(*lStaged)->GetVisibility() == EVisibility::Collapsed);
		FBlueprintDiffProjectFile lPartiallyStaged = **lStaged;
		lPartiallyStaged.Working = TEXT('M');
		TestTrue(TEXT("Additional working changes still have a stage button"),
			lFileBrowser->DoBuildStageButton(MakeShared<const FBlueprintDiffProjectFile>(MoveTemp(lPartiallyStaged)))->GetVisibility().IsVisible());
		if (!TestTrue(TEXT("Other file has an additional working edit"), FFileHelper::SaveStringToFile(TEXT("int Value = 2;\n"), *lSourceFile)))
			return;
		const TSharedRef<SBlueprintDiffChanges> lEmbedded = SNew(SBlueprintDiffChanges).ContextFilename(lFile).Compact(true);
		if (!TestTrue(TEXT("The embedded list loads"), lEmbedded->m_Request.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lEmbedded->Tick(FGeometry(), 0.0, 0.0f);
		const auto lSelected = lEmbedded->m_List->GetSelectedItems();
		TestTrue(TEXT("The open asset is selected by the embedded file list"), lSelected.Num() == 1
			&& lEmbedded->IsCurrentAsset(*lSelected[0]));
		const FString lNextName = TEXT("BP_ZNextRevision");
		const FString lNextFile = lRoot / (lNextName + TEXT(".uasset"));
		const FString lNextPackageName = (TEXT("/Game/") + lFixture) / lNextName;
		UPackage * const lNextPackage = CreatePackage(*lNextPackageName);
		const TStrongObjectPtr<UBlueprint> lNextBlueprint(FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(),
			lNextPackage, *lNextName, BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), NAME_None));
		if (!TestNotNull(TEXT("Next working Blueprint"), lNextBlueprint.Get()))
			return;
		ON_SCOPE_EXIT { lNextPackage->SetDirtyFlag(false); };
		if (!TestTrue(TEXT("The next working Blueprint is saved"), UPackage::SavePackage(lNextPackage, lNextBlueprint.Get(), *lNextFile, lSaveArgs)))
			return;
		const TCHAR * lPaneKeys[] = { TEXT("DiffWidth"), TEXT("FunctionsWidth"), TEXT("RevisionControlsHeight"), TEXT("FunctionsHeight") };
		const float lSavedSizes[] = { 0.47f, 0.55f, 0.29f, 0.61f };
		TOptional<FString> lOriginalSizes[UE_ARRAY_COUNT(lPaneKeys)];
		for (int32 lIndex = 0; lIndex < UE_ARRAY_COUNT(lPaneKeys); ++lIndex)
		{
			FString lOriginal;
			if (GConfig->GetString(lFilterSection, lPaneKeys[lIndex], lOriginal, GEditorPerProjectIni))
				lOriginalSizes[lIndex] = MoveTemp(lOriginal);
			GConfig->SetFloat(lFilterSection, lPaneKeys[lIndex], lSavedSizes[lIndex], GEditorPerProjectIni);
		}
		ON_SCOPE_EXIT
		{
			for (int32 lIndex = 0; lIndex < UE_ARRAY_COUNT(lPaneKeys); ++lIndex)
			{
				if (lOriginalSizes[lIndex])
					GConfig->SetString(lFilterSection, lPaneKeys[lIndex], **lOriginalSizes[lIndex], GEditorPerProjectIni);
				else
					GConfig->RemoveKey(lFilterSection, lPaneKeys[lIndex], GEditorPerProjectIni);
			}
		};

		// Use real Git fixture rows with the registered tab's production double-click binding.
		lRegisteredBrowser->m_Files = lFileBrowser->m_Files;
		lRegisteredBrowser->DoFilter();
		const auto lOpenRow = lRegisteredBrowser->m_VisibleFiles[0];
		lRegisteredBrowser->m_List->SetSelection(lOpenRow);
		TestTrue(TEXT("The selected file has a context menu"), lRegisteredBrowser->DoBuildMenu().IsValid());
		TestTrue(TEXT("Double-click dispatches the registered Git Changes action"), lRegisteredBrowser->m_List->Private_OnItemDoubleClicked(lOpenRow));
		const TSharedPtr<IBlueprintEditor> lOpened = FKismetEditorUtilities::GetIBlueprintEditorForObject(lWorking.Get(), false);
		if (!TestNotNull(TEXT("Double-click opens the native Blueprint editor"), lOpened.Get()))
			return;
		const TSharedRef<IBlueprintEditor> lEditor = lOpened.ToSharedRef();
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Native Blueprint toolkit host"), lHost.Get()))
			return;

		if (!TestEqual(TEXT("Git Changes opens Diff & Edit immediately"), lHost->GetContent()->GetType(), FName(TEXT("SBlueprintDiffEdit"))))
			return;
		const TSharedRef<SBlueprintDiffEdit> lDiff = StaticCastSharedRef<SBlueprintDiffEdit>(lHost->GetContent());
		ON_SCOPE_EXIT { lDiff->Close(); };
		for (int32 lIndex = 0; lIndex < UE_ARRAY_COUNT(lPaneKeys); ++lIndex)
		{
			TestTrue(FString::Printf(TEXT("Saved pane size applied to %s"), lPaneKeys[lIndex]),
				FMath::IsNearlyEqual(lDiff->m_Splitters[lIndex]->SlotAt(0).GetSizeValue(), lSavedSizes[lIndex]));
		}

		const TSharedRef<SBlueprintDiffChanges> lDiffFiles = StaticCastSharedRef<SBlueprintDiffChanges>(
			lDiff->m_Splitters[SBlueprintDiffEdit::ChangedFilesSplit]->GetChildren()->GetChildAt(1));
		if (!TestTrue(TEXT("The embedded browser reads the working Git status"),
			lDiffFiles->m_Request.IsValid() && lDiffFiles->m_Request.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lDiffFiles->Tick(FGeometry(), 0.0, 0.0f);
		lDiffFiles->m_Filter = SBlueprintDiffChanges::EFilter::Staged;
		lDiffFiles->DoFilter();
		if (!TestTrue(TEXT("A different file is the only visible row"), lDiffFiles->m_VisibleFiles.Num() == 1
			&& FPaths::IsSamePath(lDiffFiles->m_VisibleFiles[0]->Filename, lSourceFile)))
			return;
		lDiffFiles->m_List->SetSelection(lDiffFiles->m_VisibleFiles[0]);

		const TSharedRef<SWidget> lControls = lDiff->m_Splitters[SBlueprintDiffEdit::RevisionSplit]->GetChildren()->GetChildAt(0);
		FChildren * const lHeader = lControls->GetChildren()->GetChildAt(0)->GetChildren();
		if (!TestEqual(TEXT("Stage adds a third control to the revision header"), lHeader->Num(), 3))
			return;
		const TSharedRef<SWidget> lControl = lHeader->GetChildAt(1);
		if (!TestEqual(TEXT("Stage sits between the revision selector and Close Diff"),
			lControl->GetTag(), FName(TEXT("BlueprintDiffStageCurrentFile"))))
			return;
		const TSharedRef<SButton> lStageBlueprint = StaticCastSharedRef<SButton>(lControl);
		lDiff->SlatePrepass(1.0f);
		TestTrue(TEXT("Stage is enabled even when the open Blueprint is filtered out"), lStageBlueprint->IsEnabled());
		lStageBlueprint->OnKeyDown(FGeometry(), lAccept);
		TestTrue(TEXT("Activating Stage in the diff header handles the event"), lStageBlueprint->OnKeyUp(FGeometry(), lAccept).IsEventHandled());
		if (!TestTrue(TEXT("The header dispatches the real stage action"), lDiffFiles->m_StageRequest.IsValid()
			&& lDiffFiles->m_StageRequest.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lDiffFiles->Tick(FGeometry(), 0.0, 0.0f);
		if (lDiffFiles->m_Request.IsValid())
		{
			if (!TestTrue(TEXT("Git status refreshes"), lDiffFiles->m_Request.WaitFor(FTimespan::FromSeconds(12))))
				return;
			lDiffFiles->Tick(FGeometry(), 0.0, 0.0f);
		}
		const FBlueprintDiffWorkingTree lStageStatus = BlueprintDiffGit::ReadWorkingTree(BlueprintDiffGit::GetExecutable(), lFile);
		TestTrue(TEXT("Git staged the open Blueprint"), lStageStatus.Files.ContainsByPredicate([](const auto & aFile)
		{
			return aFile.Path == TEXT("BP_RealRevision.uasset") && aFile.IsStaged() && !aFile.IsWorking();
		}));
		TestTrue(TEXT("The selected source file retains its unstaged edit"), lStageStatus.Files.ContainsByPredicate([](const auto & aFile)
		{
			return aFile.Path == TEXT("A_Stage.cpp") && aFile.IsStaged() && aFile.IsWorking();
		}));
		lDiff->SlatePrepass(1.0f);
		TestFalse(TEXT("Stage disables when the open Blueprint is fully staged"), lStageBlueprint->IsEnabled());
		TestFalse(TEXT("Refreshing the Slate file list does not open another editor inline"),
			FKismetEditorUtilities::GetIBlueprintEditorForObject(lNextBlueprint.Get(), false).IsValid());
		if (!TestTrue(TEXT("Stage schedules the editor transition on the core ticker"), lDiffFiles->m_AdvanceTicker.IsValid()))
			return;
		FTSTicker::RemoveTicker(lDiffFiles->m_AdvanceTicker);
		TestFalse(TEXT("The scheduled transition runs once"), lDiffFiles->DoAdvanceAfterStage(0.0f));

		const TSharedPtr<IBlueprintEditor> lNextEditor = FKismetEditorUtilities::GetIBlueprintEditorForObject(lNextBlueprint.Get(), false);
		if (!TestNotNull(TEXT("Successful Stage opens the next working file in path order"), lNextEditor.Get()))
			return;
		ON_SCOPE_EXIT { lNextEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lNextHost = lNextEditor->GetTabManager()->GetOwnerTab();
		if (!TestTrue(TEXT("The next Blueprint also opens in Diff & Edit"),
			lNextHost && lNextHost->GetContent()->GetType() == FName(TEXT("SBlueprintDiffEdit"))))
			return;
		const TSharedRef<SBlueprintDiffEdit> lNextDiff = StaticCastSharedRef<SBlueprintDiffEdit>(lNextHost->GetContent());
		ON_SCOPE_EXIT { lNextDiff->Close(); };
		const TSharedRef<SBlueprintDiffChanges> lNextFiles = StaticCastSharedRef<SBlueprintDiffChanges>(
			lNextDiff->m_Splitters[SBlueprintDiffEdit::ChangedFilesSplit]->GetChildren()->GetChildAt(1));
		if (!lGit(TEXT("add -- A_Stage.cpp")) || !TestTrue(TEXT("The next comparison reads its Git status"),
			lNextFiles->m_Request.IsValid() && lNextFiles->m_Request.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lNextFiles->Tick(FGeometry(), 0.0, 0.0f);
		lNextFiles->StageCurrentFile();
		if (!TestTrue(TEXT("The last working file is staged"), lNextFiles->m_StageRequest.IsValid()
			&& lNextFiles->m_StageRequest.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lNextFiles->Tick(FGeometry(), 0.0, 0.0f);
		if (!TestTrue(TEXT("Git status refreshes after staging the last file"),
			lNextFiles->m_Request.IsValid() && lNextFiles->m_Request.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lNextFiles->Tick(FGeometry(), 0.0, 0.0f);
		if (!TestTrue(TEXT("Staging the last file schedules the same transition"), lNextFiles->m_AdvanceTicker.IsValid()))
			return;
		FTSTicker::RemoveTicker(lNextFiles->m_AdvanceTicker);
		lNextFiles->DoAdvanceAfterStage(0.0f);
		TestTrue(TEXT("With no working files, the current comparison stays open"),
			&lNextHost->GetContent().Get() == &lNextDiff.Get() && !lNextFiles->CanStageCurrentFile());

		TArray<FString> lBefore, lAfter;
		const FString lSnapshots = FPaths::DiffDir() / TEXT("temp-blueprint-diff-edit-revision-*.uasset");
		IFileManager::Get().FindFiles(lBefore, *lSnapshots, true, false);
		lDiff->DoStartGitHistory();
		if (!TestTrue(TEXT("Latest history entry is published by the background worker"),
			lDiff->m_LatestGitRevision.WaitFor(FTimespan::FromSeconds(12))))
			return;
		auto lFullHistory = MoveTemp(lDiff->m_GitHistoryRequest);
		lDiff->DoProcessGitHistory();
		if (!TestTrue(TEXT("The snapshot request starts while full history still awaits delivery"),
			lDiff->m_RevisionRequest.IsValid() && lDiff->m_RevisionRequest.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lDiff->DoFinishRevision();
		if (!TestTrue(TEXT("An isolated serialized revision was applied"), lDiff->m_RevisionAsset.IsValid()
			&& lDiff->m_RevisionAsset.Get() != lWorking.Get() && lDiff->m_Commit.Subject == TEXT("Before")))
		{
			AddInfo(lDiff->m_Status.ToString());
			return;
		}
		TestEqual(TEXT("The revision retains the asset's original package path"), lDiff->m_RevisionSourcePackage, FName(*lPackageName));
		TestFalse(TEXT("The serialized self-reference array has no type change"), lDiff->m_Settings.ContainsByPredicate([lSelfArray](const auto & aChange)
		{
			return aChange.Target.Kind == EBlueprintSettingKind::MemberProperty && aChange.Target.Member == lSelfArray
				&& aChange.Target.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType);
		}));
		IFileManager::Get().FindFiles(lAfter, *lSnapshots, true, false);
		TestEqual(TEXT("Loaded snapshots are removed after detaching the linker"), lAfter.Num(), lBefore.Num());
		const TWeakObjectPtr<UObject> lActiveRevision(lDiff->m_RevisionAsset.Get());
		lDiff->m_GitHistoryRequest = MoveTemp(lFullHistory);
		if (!TestTrue(TEXT("Full history completes separately"), lDiff->m_GitHistoryRequest.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lDiff->DoProcessGitHistory();
		TestTrue(TEXT("History publication retains the already loaded revision"),
			lActiveRevision.Get() == lDiff->m_RevisionAsset.Get() && !lDiff->m_RevisionRequest.IsValid());
		if (!TestEqual(TEXT("Full history contains the committed file"), lDiff->m_Revisions.Num(), 1))
			return;
		lDiff->DoLoadRevision(lDiff->m_Revisions[0]);
		TestFalse(TEXT("Selecting the same revision from the full list skips package loading"), lDiff->m_RevisionRequest.IsValid());
		const auto * lRow = lDiff->m_Graphs.FindByPredicate([lGraph](const auto & aRow) { return aRow->Root.Working.Get() == lGraph; });
		if (!TestNotNull(TEXT("Changed function row"), lRow))
			return;

		lDiff->m_GraphList->SetSelection(*lRow);
		TestTrue(TEXT("The function still shows the removed node"), lDiff->m_Changes.ContainsByPredicate([](const auto & aChange)
		{
			return aChange->GraphRevert.Kind == EBlueprintGraphRevertKind::RemovedNode;
		}));
		TestFalse(TEXT("The function omits the serialized local self-reference type difference"), lDiff->m_Changes.ContainsByPredicate([](const auto & aChange)
		{
			return aChange->LocalVariable.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, VarType);
		}));
		TestTrue(TEXT("The function has a native context action"), lDiff->DoBuildGraphMenu().IsValid());
		lDiff->DoRevertFunction(*lRow, TWeakObjectPtr<UBlueprint>(CastChecked<UBlueprint>(lDiff->m_RevisionAsset.Get())));
		FKismetEditorUtilities::CompileBlueprint(lWorking.Get());
		TestTrue(TEXT("Reverted Blueprint compiles"), lWorking->Status != BS_Error);
		if (!TestTrue(TEXT("Reverted package can be saved"), UPackage::SavePackage(lPackage, lWorking.Get(), *lFile, lSaveArgs)))
			return;

		const FString lCopy = FPaths::CreateTempFilename(*FPaths::DiffDir(), TEXT("BlueprintDiffEditVerifySave-"), TEXT(".uasset"));
		if (!TestEqual(TEXT("Saved asset copied for independent reload"), IFileManager::Get().Copy(*lCopy, *lFile), static_cast<uint32>(COPY_OK)))
			return;
		ON_SCOPE_EXIT { IFileManager::Get().Delete(*lCopy, false, true, true); };
		UPackage * const lReloaded = DiffUtils::LoadPackageForDiff(FPackagePath::FromLocalPath(lCopy), FPackagePath::FromLocalPath(lFile));
		ON_SCOPE_EXIT { if (lReloaded) ResetLoaders(lReloaded); };
		UBlueprint * const lSaved = lReloaded ? FindObject<UBlueprint>(lReloaded, TEXT("BP_RealRevision")) : nullptr;
		const UEdGraph * const lSavedGraph = lSaved ? FindObject<UEdGraph>(lSaved, *FUNCTION_NAME.ToString()) : nullptr;
		TArray<UK2Node_IfThenElse *> lBranches;
		if (TestNotNull(TEXT("Saved function reopened from disk"), lSavedGraph))
			lSavedGraph->GetNodesOfClass(lBranches);
		if (TestEqual(TEXT("Restored node persists on disk"), lBranches.Num(), 1))
			TestEqual(TEXT("Restored node position persists"), lBranches[0]->NodePosX, 1234);
	});

	It("Formats only the working graph in the real Diff panel", [this]
	{
		if (!FModuleManager::Get().IsModuleLoaded(TEXT("GraphFormatter")))
		{
			AddInfo(TEXT("GraphFormatter is disabled. The joint command requires both plugins."));
			return;
		}
		const TStrongObjectPtr<UBlueprint> lRevision(CreateFixtureBlueprint());
		const TStrongObjectPtr<UBlueprint> lWorking(CreateFixtureBlueprint());
		ON_SCOPE_EXIT
		{
			lWorking->GetOutermost()->SetDirtyFlag(false);
			lRevision->GetOutermost()->SetDirtyFlag(false);
		};
		const auto lAddChain = [](UEdGraph & aGraph, int32 aY)
		{
			FGraphNodeCreator<UK2Node_IfThenElse> lFirstCreator(aGraph);
			UK2Node_IfThenElse * const lFirst = lFirstCreator.CreateNode();
			lFirstCreator.Finalize();
			FGraphNodeCreator<UK2Node_IfThenElse> lSecondCreator(aGraph);
			UK2Node_IfThenElse * const lSecond = lSecondCreator.CreateNode();
			lSecondCreator.Finalize();
			lSecond->NodePosX = 2400;
			lSecond->NodePosY = aY;
			lFirst->FindPinChecked(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(lSecond->FindPinChecked(UEdGraphSchema_K2::PN_Execute));
			return lSecond;
		};
		UEdGraph * const lWorkingGraph = lWorking->UbergraphPages[0];
		UK2Node_IfThenElse * const lWorkingTarget = lAddChain(*lWorkingGraph, 1700);
		UK2Node_IfThenElse * const lRevisionTarget = lAddChain(*lRevision->UbergraphPages[0], 1900);

		FBlueprintEditorModule & lModule = FModuleManager::LoadModuleChecked<FBlueprintEditorModule>("Kismet");
		const TSharedRef<IBlueprintEditor> lEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lWorking.Get(), false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		const TSharedPtr<SGraphEditor> lGraph = lEditor->OpenGraphAndBringToFront(lWorkingGraph, false);
		const auto lCommand = FInputBindingManager::Get().FindCommandInContext(TEXT("GraphFormatterEditor"), TEXT("FormatGraph"));
		if (!TestTrue(TEXT("The native editor, graph and formatter command are available"), lHost && lGraph && lCommand))
			return;

		const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lWorking.Get());
		lHost->SetContent(lDiff);
		ON_SCOPE_EXIT { lDiff->Close(); };
		lDiff->m_RevisionAsset.Reset(lRevision.Get());
		lDiff->DoRebuildGraphList();
		if (!TestTrue(TEXT("The real panel shows the working graph and historical comparison"), lDiff->m_RevisionGraphEditor.IsValid()
			&& lEditor->GetFocusedGraph() == lWorkingGraph))
			return;
		lGraph->ClearSelectionSet();
		lGraph->GetGraphPanel()->Update();
		lHost->SlatePrepass(1.0f);
		TestTrue(TEXT("Working toolkit executes its Format Graph action"), lEditor->GetToolkitCommands()->TryExecuteAction(lCommand.ToSharedRef()));
		TestTrue(TEXT("Format Graph changed the live graph"), lWorkingTarget->NodePosY != 1700 || lWorkingTarget->NodePosX != 2400);
		TestEqual(TEXT("Historical graph Y remains unchanged"), lRevisionTarget->NodePosY, 1900);
		TestEqual(TEXT("Historical graph X remains unchanged"), lRevisionTarget->NodePosX, 2400);
	});

	It("Registers Diff and Edit after Debugging in a Blueprint editor toolbar", [this]
	{
		const TStrongObjectPtr<UBlueprint> lBlueprint(CreateFixtureBlueprint());
		if (!TestNotNull(TEXT("Working Blueprint"), lBlueprint.Get()))
			return;

		ON_SCOPE_EXIT { lBlueprint->GetOutermost()->SetDirtyFlag(false); };
		FBlueprintEditorModule & lModule = FModuleManager::LoadModuleChecked<FBlueprintEditorModule>("Kismet");
		const TArray<UBlueprint *> lBlueprints{ lBlueprint.Get() };
		const TSharedRef<IBlueprintEditor> lEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lBlueprints, false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };

		UBlueprintEditorToolMenuContext * const lBlueprintContext = NewObject<UBlueprintEditorToolMenuContext>();
		lBlueprintContext->BlueprintEditor = StaticCastSharedRef<FBlueprintEditor>(lEditor);
		FToolMenuContext lMenuContext;
		lMenuContext.AddObject(lBlueprintContext);
		FName lParentMenu;
		const UToolMenu * const lToolbar = UToolMenus::Get()->GenerateMenu(lEditor->GetToolMenuToolbarName(lParentMenu), lMenuContext);
		if (!TestNotNull(TEXT("Generated Blueprint toolbar"), lToolbar))
			return;

		const int lButtonSection = lToolbar->Sections.IndexOfByPredicate([](const FToolMenuSection & aSection)
		{
			return aSection.FindEntry("BlueprintDiffEditToolbarButton") != nullptr;
		});
		if (!TestTrue(TEXT("Diff and Edit toolbar button"), lButtonSection != INDEX_NONE))
			return;

		const int lDebuggingIndex = lToolbar->Sections.IndexOfByPredicate([](const FToolMenuSection & aSection)
		{
			return aSection.Name == FName(TEXT("Debugging"));
		});
		TestTrue(TEXT("Diff and Edit follows Debugging"), lDebuggingIndex != INDEX_NONE && lButtonSection > lDebuggingIndex);
	});

	It("Applies native diff outlines to the editable graph and clears them when the graph changes or Diff closes", [this]
	{
		const TStrongObjectPtr<UBlueprint> lRevision(CreateFixtureBlueprint());
		const TStrongObjectPtr<UBlueprint> lWorking(CreateFixtureBlueprint());
		ON_SCOPE_EXIT
		{
			lRevision->GetOutermost()->SetDirtyFlag(false);
			lWorking->GetOutermost()->SetDirtyFlag(false);
		};

		const auto lAddFunction = [](UBlueprint * aBlueprint, FName aName)
		{
			UEdGraph * const lGraph = FBlueprintEditorUtils::CreateNewGraph(aBlueprint, aName,
				UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(aBlueprint, lGraph, true, nullptr);
			return lGraph;
		};
		const auto lAddBranch = [](UEdGraph * aGraph)
		{
			FGraphNodeCreator<UK2Node_IfThenElse> lCreator(*aGraph);
			UK2Node_IfThenElse * const lNode = lCreator.CreateNode();
			lCreator.Finalize();
			return lNode;
		};

		UEdGraph * const lOldGraph = lAddFunction(lRevision.Get(), TEXT("ReviewFunction"));
		UEdGraph * const lWorkingGraph = lAddFunction(lWorking.Get(), TEXT("ReviewFunction"));
		UEdGraph * const lAddedGraph = lAddFunction(lWorking.Get(), TEXT("NewFunction"));
		UK2Node_IfThenElse * const lOld = lAddBranch(lOldGraph);
		UK2Node_IfThenElse * const lMoved = lAddBranch(lWorkingGraph);
		lMoved->NodeGuid = lOld->NodeGuid;
		lMoved->NodePosX = lOld->NodePosX + 320;
		UK2Node_IfThenElse * const lNewFunctionNode = lAddBranch(lAddedGraph);

		FGraphNodeCreator<UK2Node_Knot> lRemovedCreator(*lOldGraph);
		lRemovedCreator.CreateNode();
		lRemovedCreator.Finalize();
		auto * const lOldSource = lAddBranch(lOldGraph);
		auto * const lWorkingSource = lAddBranch(lWorkingGraph);
		lWorkingSource->NodeGuid = lOldSource->NodeGuid;
		auto * const lOldFirstTarget = lAddBranch(lOldGraph);
		auto * const lWorkingFirstTarget = lAddBranch(lWorkingGraph);
		lWorkingFirstTarget->NodeGuid = lOldFirstTarget->NodeGuid;
		auto * const lOldSecondTarget = lAddBranch(lOldGraph);
		auto * const lWorkingSecondTarget = lAddBranch(lWorkingGraph);
		lWorkingSecondTarget->NodeGuid = lOldSecondTarget->NodeGuid;
		lWorkingFirstTarget->NodeComment = TEXT("Working comment");
		lWorkingSecondTarget->NodePosX = lOldSecondTarget->NodePosX + 640;
		lOldSource->FindPinChecked(UEdGraphSchema_K2::PN_Then, EGPD_Output)->MakeLinkTo(lOldFirstTarget->GetExecPin());
		lWorkingSource->FindPinChecked(UEdGraphSchema_K2::PN_Then, EGPD_Output)->MakeLinkTo(lWorkingSecondTarget->GetExecPin());
		UK2Node_IfThenElse * const lAdded = lAddBranch(lWorkingGraph);

		FBlueprintEditorModule & lModule = FModuleManager::LoadModuleChecked<FBlueprintEditorModule>("Kismet");
		const TSharedRef<IBlueprintEditor> lEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lWorking.Get(), false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		const TSharedPtr<SGraphEditor> lWorkingEditor = lEditor->OpenGraphAndBringToFront(lWorkingGraph, false);
		if (!TestNotNull(TEXT("Native Blueprint editor host"), lHost.Get())
			|| !TestTrue(TEXT("Native graph panel exists"), lWorkingEditor && lWorkingEditor->GetGraphPanel()))
		{
			return;
		}

		SGraphPanel & lWorkingPanel = *lWorkingEditor->GetGraphPanel();
		auto & lWorkingResults = BlueprintDiffGraphPanel::GetResults(lWorkingPanel);
		TestFalse(TEXT("A regular graph opens without diff results"), lWorkingResults.IsValid());
		const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lWorking.Get());
		lHost->SetContent(lDiff);
		ON_SCOPE_EXIT { lDiff->Close(); };

		lDiff->m_RevisionAsset.Reset(lRevision.Get());
		lDiff->DoRebuildGraphList();
		if (!TestTrue(TEXT("Diff results are installed on the original editable panel"), lWorkingResults.IsValid()))
			return;

		const auto lIsAdded = [](const FDiffSingleResult & aResult, const UEdGraphNode * aNode)
		{
			return aResult.Node1 == aNode && aResult.Diff == EDiffType::NODE_ADDED && aResult.Category == EDiffType::ADDITION;
		};
		TestTrue(TEXT("Moved node has the native minor diff color and references the old node"), lWorkingResults->ContainsByPredicate(
			[lMoved, lOld](const FDiffSingleResult & aResult)
			{
				return aResult.Node1 == lMoved && aResult.Node2 == lOld && aResult.Diff == EDiffType::NODE_MOVED
					&& aResult.Category == EDiffType::MINOR;
			}));
		TestTrue(TEXT("Added node has the native addition color"), lWorkingResults->ContainsByPredicate(
			[lAdded, &lIsAdded](const FDiffSingleResult & aResult) { return lIsAdded(aResult, lAdded); }));

		using EKind = EBlueprintGraphRevertKind;
		const auto lFirstChange = [&](EKind aKind, TOptional<EDiffType::Type> aLinkKind = {})
		{
			return lDiff->m_Changes.IndexOfByPredicate([&](const auto & aChange)
			{
				return aChange->GraphRevert.Kind == aKind && (!aLinkKind.IsSet() || aChange->GraphRevert.LinkKind == aLinkKind.GetValue());
			});
		};
		const int32 lRemovedRow = lFirstChange(EKind::RemovedNode);
		const int32 lAddedChange = lFirstChange(EKind::AddedNode);
		const int32 lLinkMoved = lFirstChange(EKind::Link, EDiffType::PIN_LINKEDTO_NODE);
		const int32 lCommentRow = lFirstChange(EKind::Comment);
		const int32 lMoveRow = lFirstChange(EKind::Position);
		TestTrue(TEXT("Change rows show removals, additions, moved links, other edits, then moved nodes"),
			lRemovedRow >= 0 && lRemovedRow < lAddedChange && lAddedChange < lLinkMoved
			&& lLinkMoved < lCommentRow && lCommentRow < lMoveRow);
		TestTrue(TEXT("Moved nodes keep their original order within the last group"), lMoveRow != INDEX_NONE
			&& lDiff->m_Changes[lMoveRow]->WorkingNode == lMoved->NodeGuid
			&& lDiff->m_Changes.Last()->WorkingNode == lWorkingSecondTarget->NodeGuid);

		lMoved->NodePosX = lOld->NodePosX;
		lWorkingGraph->NotifyGraphChanged();
		TestTrue(TEXT("Editing the live graph schedules a refresh"), lDiff->m_RefreshAt > 0.0);
		lDiff->m_RefreshAt = FPlatformTime::Seconds();
		lDiff->Tick(FGeometry(), 0.0, 0.0f);
		TestTrue(TEXT("Reverting a node's position clears its outline"), lWorkingResults && !lWorkingResults->ContainsByPredicate(
			[lMoved](const FDiffSingleResult & aResult) { return aResult.Node1 == lMoved; }));

		const SBlueprintDiffEdit::FGraphPtr * const lAddedRow = lDiff->m_Graphs.FindByPredicate(
			[lAddedGraph](const SBlueprintDiffEdit::FGraphPtr & aRow) { return aRow->Root.Working.Get() == lAddedGraph; });
		if (!TestNotNull(TEXT("Added function row"), lAddedRow))
			return;
		lDiff->m_GraphList->SetSelection(*lAddedRow, ESelectInfo::OnMouseClick);
		const TSharedPtr<SGraphEditor> lAddedEditor = lDiff->m_WorkingGraphEditor.Pin();
		TestFalse(TEXT("Switching functions clears the old working panel"), lWorkingResults.IsValid());
		if (!TestTrue(TEXT("The added function uses a native graph panel"), lAddedEditor && lAddedEditor->GetGraphPanel()))
			return;
		const auto & lAddedResults = BlueprintDiffGraphPanel::GetResults(*lAddedEditor->GetGraphPanel());
		TestTrue(TEXT("Nodes of a wholly added function get the native addition color"), lAddedResults
			&& lAddedResults->ContainsByPredicate([lNewFunctionNode, &lIsAdded](const FDiffSingleResult & aResult)
			{
				return lIsAdded(aResult, lNewFunctionNode);
			}));

		lDiff->Close();
		TestFalse(TEXT("Close Diff clears outlines from the editable graph"), lAddedResults.IsValid());
	});

	LatentIt("Frames moved Event Graph nodes in both graph panes and keeps function rollback scoped", FTimespan::FromSeconds(12.0), [this](const FDoneDelegate & aDone)
	{
		const TSharedRef<TStrongObjectPtr<UBlueprint>> lRevision = MakeShared<TStrongObjectPtr<UBlueprint>>(CreateFixtureBlueprint());
		const TSharedRef<TStrongObjectPtr<UBlueprint>> lWorking = MakeShared<TStrongObjectPtr<UBlueprint>>(CreateFixtureBlueprint());
		const auto lAddBranch = [](UBlueprint * aBlueprint, int32 aX, int32 aY)
		{
			FGraphNodeCreator<UK2Node_IfThenElse> lCreator(*aBlueprint->UbergraphPages[0]);
			UK2Node_IfThenElse * const lNode = lCreator.CreateNode();
			lCreator.Finalize();
			lNode->NodePosX = aX;
			lNode->NodePosY = aY;
			return lNode;
		};

		UK2Node_IfThenElse * const lOldNode = lAddBranch(lRevision->Get(), 720, 140);
		UK2Node_IfThenElse * const lWorkingNode = lAddBranch(lWorking->Get(), 1410, -280);
		lWorkingNode->NodeGuid = lOldNode->NodeGuid;
		FBlueprintEditorModule & lModule = FModuleManager::LoadModuleChecked<FBlueprintEditorModule>("Kismet");
		const TSharedRef<IBlueprintEditor> lEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lWorking->Get(), false);
		bool lFixtureReady = false;
		ON_SCOPE_EXIT
		{
			if (!lFixtureReady)
			{
				lRevision->Get()->GetOutermost()->SetDirtyFlag(false);
				lWorking->Get()->GetOutermost()->SetDirtyFlag(false);
				lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed);
				aDone.Execute();
			}
		};
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		const TSharedPtr<SGraphEditor> lGraph = lEditor->OpenGraphAndBringToFront(lWorkingNode->GetGraph(), false);
		if (!TestNotNull(TEXT("Blueprint editor host"), lHost.Get())
			|| !TestTrue(TEXT("Working graph is available"), lGraph && lGraph->GetGraphPanel()))
		{
			return;
		}

		const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lWorking->Get());
		lHost->SetContent(lDiff);
		lDiff->m_RevisionAsset.Reset(lRevision->Get());
		lDiff->DoRebuildGraphList();
		TestTrue(TEXT("The changed Event Graph is selected"),
			lDiff->m_SelectedGraph && lDiff->m_SelectedGraph->Root.Working.Get() == lWorkingNode->GetGraph());
		TestFalse(TEXT("Event Graph cannot use function rollback"), lDiff->CanRevertFunction(lDiff->m_SelectedGraph));
		const auto & lHighlights = BlueprintDiffGraphPanel::GetResults(*lGraph->GetGraphPanel());
		TestTrue(TEXT("The changed Event Graph node has a native diff outline"), lHighlights
			&& lHighlights->ContainsByPredicate([lWorkingNode](const FDiffSingleResult & aResult) { return aResult.Node1 == lWorkingNode; }));
		if (!TestTrue(TEXT("Opening the Event Graph queues its first changed node"), lDiff->m_PendingFocus
			&& lDiff->m_PendingFocus->WorkingNode == lWorkingNode->NodeGuid))
		{
			lDiff->Close();
			return;
		}

		lFixtureReady = true;
		const double lDeadline = FPlatformTime::Seconds() + 5.0;
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda(
			[this, lEditor, lRevision, lWorking, lDiff, lGraph, lOldNode, lWorkingNode, lDeadline, aDone](float)
			{
				if (lDiff->m_PendingFocus && FPlatformTime::Seconds() < lDeadline)
					return true;

				ON_SCOPE_EXIT
				{
					lDiff->Close();
					lRevision->Get()->GetOutermost()->SetDirtyFlag(false);
					lWorking->Get()->GetOutermost()->SetDirtyFlag(false);
					lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed);
					aDone.Execute();
				};

				const auto lCheckFrame = [this](const TCHAR * aLabel, const SGraphPanel & aPanel, UEdGraphNode * aNode)
				{
					FVector2f lMin, lMax;
					if (!TestTrue(aLabel, aPanel.GetBoundsForNode(aNode, lMin, lMax)))
						return;

					const FVector2f lDimensions(aPanel.GetTickSpaceGeometry().GetLocalSize());
					const FVector2f lAnchor(lMin.X, (lMin.Y + lMax.Y) * 0.5f);
					const FVector2f lOnScreen = (lAnchor - FVector2f(aPanel.GetViewOffset())) * aPanel.GetZoomAmount();
					TestTrue(FString::Printf(TEXT("%s anchors the node at 20%% across and 50%% down (actual %.1f, %.1f in %.1f x %.1f)"),
						aLabel, lOnScreen.X, lOnScreen.Y, lDimensions.X, lDimensions.Y),
						lDimensions.X > 0.0f && lDimensions.Y > 0.0f
						&& lOnScreen.Equals(lDimensions * FVector2f(0.20f, 0.50f), 2.0f));
				};

				if (TestTrue(TEXT("Revision graph panel is available"),
					lDiff->m_RevisionGraphEditor && lDiff->m_RevisionGraphEditor->GetGraphPanel()))
				{
					lCheckFrame(TEXT("Revision pane"), *lDiff->m_RevisionGraphEditor->GetGraphPanel(), lOldNode);
				}
				lCheckFrame(TEXT("Working pane"), *lGraph->GetGraphPanel(), lWorkingNode);
				TestTrue(TEXT("Diff focus preserves an empty working selection for Format Graph"), lGraph->GetSelectedNodes().IsEmpty());
				return false;
			}));
	});

	It("Keeps the changed list beside both revision panes and lets each divider resize", [this]
	{
		const TStrongObjectPtr<UBlueprint> lBlueprint(CreateFixtureBlueprint());
		if (!TestNotNull(TEXT("Working Blueprint"), lBlueprint.Get()))
			return;

		ON_SCOPE_EXIT { lBlueprint->GetOutermost()->SetDirtyFlag(false); };
		FBlueprintEditorModule & lModule = FModuleManager::LoadModuleChecked<FBlueprintEditorModule>("Kismet");
		const TSharedRef<IBlueprintEditor> lEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lBlueprint.Get(), false);
		ON_SCOPE_EXIT { lEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Native Blueprint editor host"), lHost.Get()))
			return;

		const TSharedRef<SBlueprintDiffEdit> lDiff = SNew(SBlueprintDiffEdit, lEditor, lHost.ToSharedRef(), lBlueprint.Get());
		lHost->SetContent(lDiff);
		ON_SCOPE_EXIT { lDiff->Close(); };

		FChildren * const lRootChildren = lDiff->GetChildren();
		if (!TestEqual(TEXT("One layout root"), lRootChildren->Num(), 1))
			return;
		const TSharedRef<SWidget> lRoot = lRootChildren->GetChildAt(0);
		if (!TestEqual(TEXT("Root is the diff/editor splitter"), lRoot->GetType(), FName(TEXT("SSplitter")))
			|| !TestEqual(TEXT("Diff and working editor slots"), lRoot->GetChildren()->Num(), 2))
		{
			return;
		}

		FChildren * const lBorderChildren = lRoot->GetChildren()->GetChildAt(0)->GetChildren();
		if (!TestEqual(TEXT("One column splitter in the diff border"), lBorderChildren->Num(), 1))
			return;
		const TSharedRef<SWidget> lColumns = lBorderChildren->GetChildAt(0);
		if (!TestEqual(TEXT("Functions and revision column splitter"), lColumns->GetType(), FName(TEXT("SSplitter")))
			|| !TestEqual(TEXT("Two diff columns"), lColumns->GetChildren()->Num(), 2))
		{
			return;
		}
		const TSharedRef<SWidget> lLeft = lColumns->GetChildren()->GetChildAt(0);
		if (!TestEqual(TEXT("Functions and changed files splitter"), lLeft->GetType(), FName(TEXT("SSplitter")))
			|| !TestEqual(TEXT("Two panes in the left column"), lLeft->GetChildren()->Num(), 2))
			return;
		TestEqual(TEXT("Changed function list occupies the upper left pane"),
			lLeft->GetChildren()->GetChildAt(0)->GetTag(), FName(TEXT("BlueprintDiffEditFunctions")));
		TestEqual(TEXT("Changed files occupy the lower left pane"),
			lLeft->GetChildren()->GetChildAt(1)->GetType(), FName(TEXT("SBlueprintDiffChanges")));

		const TSharedRef<SWidget> lRevision = lColumns->GetChildren()->GetChildAt(1);
		if (!TestEqual(TEXT("Revision header and graph splitter"), lRevision->GetType(), FName(TEXT("SSplitter")))
			|| !TestEqual(TEXT("Two revision panes"), lRevision->GetChildren()->Num(), 2))
		{
			return;
		}
		TestEqual(TEXT("Revision controls occupy the upper right pane"),
			lRevision->GetChildren()->GetChildAt(0)->GetTag(), FName(TEXT("BlueprintDiffEditRevisionControls")));
		TestEqual(TEXT("Old graph occupies the lower right pane"),
			lRevision->GetChildren()->GetChildAt(1)->GetTag(), FName(TEXT("BlueprintDiffEditBaselinePreview")));

		constexpr TCHAR SECTION[] = TEXT("BlueprintDiffEdit.Layout");
		const TCHAR * const lKeys[] = { TEXT("DiffWidth"), TEXT("FunctionsWidth"), TEXT("RevisionControlsHeight"), TEXT("FunctionsHeight") };
		FString lOriginalValues[UE_ARRAY_COUNT(lKeys)];
		bool lHadValues[UE_ARRAY_COUNT(lKeys)];
		for (int32 lIndex = 0; lIndex < UE_ARRAY_COUNT(lKeys); ++lIndex)
			lHadValues[lIndex] = GConfig->GetString(SECTION, lKeys[lIndex], lOriginalValues[lIndex], GEditorPerProjectIni);
		ON_SCOPE_EXIT
		{
			for (int32 lIndex = 0; lIndex < UE_ARRAY_COUNT(lKeys); ++lIndex)
			{
				if (lHadValues[lIndex])
					GConfig->SetString(SECTION, lKeys[lIndex], *lOriginalValues[lIndex], GEditorPerProjectIni);
				else
					GConfig->RemoveKey(SECTION, lKeys[lIndex], GEditorPerProjectIni);
			}
			GConfig->Flush(false, GEditorPerProjectIni);
		};

		const TStrongObjectPtr<UBlueprint> lOtherBlueprint(CreateFixtureBlueprint());
		ON_SCOPE_EXIT { lOtherBlueprint->GetOutermost()->SetDirtyFlag(false); };
		const TSharedRef<IBlueprintEditor> lOtherEditor = lModule.CreateBlueprintEditor(EToolkitMode::Standalone, nullptr, lOtherBlueprint.Get(), false);
		ON_SCOPE_EXIT { lOtherEditor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
		const TSharedPtr<SDockTab> lOtherHost = lOtherEditor->GetTabManager()->GetOwnerTab();
		if (!TestNotNull(TEXT("Second Blueprint editor host"), lOtherHost.Get()))
			return;

		const TSharedRef<SBlueprintDiffEdit> lOtherDiff = SNew(SBlueprintDiffEdit, lOtherEditor, lOtherHost.ToSharedRef(), lOtherBlueprint.Get());
		lOtherHost->SetContent(lOtherDiff);
		ON_SCOPE_EXIT { lOtherDiff->Close(); };

		lDiff->SlatePrepass(1.0f);
		DoCheckDivider(StaticCastSharedRef<SSplitter>(lRoot).Get(), FVector2f(2400.0f, 850.0f), true);
		DoCheckDivider(StaticCastSharedRef<SSplitter>(lColumns).Get(), FVector2f(1100.0f, 850.0f), true);
		DoCheckDivider(StaticCastSharedRef<SSplitter>(lRevision).Get(), FVector2f(470.0f, 850.0f), false);
		DoCheckDivider(StaticCastSharedRef<SSplitter>(lLeft).Get(), FVector2f(410.0f, 850.0f), false);

		for (int32 lIndex = 0; lIndex < UE_ARRAY_COUNT(lKeys); ++lIndex)
		{
			const float lSize = lDiff->m_Splitters[lIndex]->SlotAt(0).GetSizeValue();
			float lSaved = 0.0f;
			TestTrue(lKeys[lIndex], GConfig->GetFloat(SECTION, lKeys[lIndex], lSaved, GEditorPerProjectIni)
				&& FMath::IsNearlyEqual(lSize, lSaved, 0.0001f));
			TestEqual(TEXT("The Blueprint already open uses the new size"), lOtherDiff->m_Splitters[lIndex]->SlotAt(0).GetSizeValue(), lSize);
		}

		lDiff->Close();
		lOtherDiff->Close();
		const TSharedRef<SBlueprintDiffEdit> lReopened = SNew(SBlueprintDiffEdit, lOtherEditor, lOtherHost.ToSharedRef(), lOtherBlueprint.Get());
		lOtherHost->SetContent(lReopened);
		ON_SCOPE_EXIT { lReopened->Close(); };
		for (int32 lIndex = 0; lIndex < UE_ARRAY_COUNT(lKeys); ++lIndex)
		{
			TestTrue(TEXT("Reopening a different Blueprint restores its saved divider"),
				FMath::IsNearlyEqual(lReopened->m_Splitters[lIndex]->SlotAt(0).GetSizeValue(),
					lDiff->m_Splitters[lIndex]->SlotAt(0).GetSizeValue(), 0.0001f));
		}
	});
}

#endif
