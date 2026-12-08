#include "SBlueprintDiffEdit.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "BlueprintDiffGraphPanel.h"
#include "Editor.h"
#include "Framework/Commands/UICommandList.h"
#include "Framework/Docking/TabManager.h"
#include "GraphEditor.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "IMaterialEditor.h"
#include "MaterialEditorActions.h"
#include "MaterialEditor/MaterialEditorInstanceConstant.h"
#include "MaterialGraph/MaterialGraph.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Misc/AutomationTest.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "ToolMenus.h"
#include "Toolkits/AssetEditorToolkitMenuContext.h"
#include "Toolkits/ToolkitManager.h"
#include "SGraphPanel.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UnrealType.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Layout/SSplitter.h"

BEGIN_DEFINE_SPEC(FMaterialDiffTests, "BlueprintDiffEdit.Material",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
END_DEFINE_SPEC(FMaterialDiffTests)

namespace
{
	TSharedPtr<SBlueprintDiffEdit> OpenMaterialFixture(FAutomationTestBase & aTest, UMaterialInterface * aMaterial)
	{
		auto * const lSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		if (!aTest.TestTrue(TEXT("The native material editor opens"), lSubsystem->OpenEditorForAsset(aMaterial)))
			return nullptr;

		const TSharedPtr<IToolkit> lToolkit = FToolkitManager::Get().FindEditorForAsset(aMaterial);
		if (!aTest.TestTrue(TEXT("The native material toolkit is registered"), lToolkit.IsValid()))
			return nullptr;
		const TSharedPtr<IMaterialEditor> lEditor = StaticCastSharedPtr<IMaterialEditor>(lToolkit);
		const TSharedPtr<SDockTab> lHost = lEditor->GetTabManager()->GetOwnerTab();
		if (!aTest.TestNotNull(TEXT("The native material toolkit has a host tab"), lHost.Get()))
			return nullptr;

		UAssetEditorToolkitMenuContext * const lContext = NewObject<UAssetEditorToolkitMenuContext>();
		lContext->Toolkit = lEditor;
		const FName lMenuName = aMaterial->IsA<UMaterial>()
			? FName(TEXT("AssetEditor.MaterialEditor.ToolBar")) : FName(TEXT("AssetEditor.MaterialInstanceEditor.ToolBar"));
		const FToolMenuContext lMenuContext(lContext);
		UToolMenu * const lMenu = UToolMenus::Get()->GenerateMenu(lMenuName, lMenuContext);
		FToolMenuSection * const lSection = lMenu ? lMenu->FindSection(TEXT("BlueprintDiffEdit")) : nullptr;
		FToolMenuEntry * const lButton = lSection ? lSection->FindEntry(TEXT("BlueprintDiffEditToolbarButton")) : nullptr;
		if (!aTest.TestTrue(TEXT("The toolbar exposes the shared Diff & Edit action"),
			lButton && lButton->Label.Get().ToString() == TEXT("Diff & Edit") && lButton->TryExecuteToolUIAction(lMenuContext)))
			return nullptr;

		if (!aTest.TestEqual(TEXT("The action opens the shared Blueprint comparison widget"), lHost->GetContent()->GetType(),
			FName(TEXT("SBlueprintDiffEdit"))))
			return nullptr;
		return StaticCastSharedRef<SBlueprintDiffEdit>(lHost->GetContent());
	}

	void CloseMaterialFixture(const TSharedPtr<SBlueprintDiffEdit> & aDiff, UMaterialInterface * aMaterial)
	{
		if (aDiff)
			aDiff->Close();
		if (IAssetEditorInstance * const lInstance = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(aMaterial, false))
			lInstance->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed);
	}
}

void FMaterialDiffTests::Define()
{
	It("Loads a real Git material revision and compares graphs without editing the working asset", [this]
	{
		const FString lFolder = TEXT("MaterialDiffFixture_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
		const FString lRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / lFolder);
		IFileManager::Get().MakeDirectory(*lRoot, true);
		ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*lRoot, false, true); };
		const FString lFile = lRoot / TEXT("M_Fixture.uasset");
		UPackage * const lPackage = CreatePackage(*(TEXT("/Game/") + lFolder + TEXT("/M_Fixture")));
		const TStrongObjectPtr<UMaterial> lMaterial(NewObject<UMaterial>(lPackage, TEXT("M_Fixture"), RF_Public | RF_Standalone));
		ON_SCOPE_EXIT { lPackage->SetDirtyFlag(false); };

		UMaterialExpressionConstant * const lExpression = NewObject<UMaterialExpressionConstant>(lMaterial.Get());
		lExpression->Material = lMaterial.Get();
		lExpression->UpdateMaterialExpressionGuid(true, false);
		lExpression->R = 0.25f;
		lMaterial->GetExpressionCollection().AddExpression(lExpression);
		lMaterial->GetExpressionInputForProperty(MP_EmissiveColor)->Connect(0, lExpression);

		FSavePackageArgs lSaveArgs;
		lSaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
		if (!TestTrue(TEXT("Baseline material saved"), UPackage::SavePackage(lPackage, lMaterial.Get(), *lFile, lSaveArgs)))
			return;
		const auto lGit = [&](const TCHAR * aCommand)
		{
			int32 lExit = INDEX_NONE;
			FString lOutput, lError;
			const FString lArguments = FString::Printf(TEXT("-C \"%s\" -c core.hooksPath=.git/no-hooks -c user.name=Fixture ")
				TEXT("-c user.email=diff@example.invalid -c commit.gpgsign=false %s"), *lRoot, aCommand);
			return TestTrue(aCommand, FPlatformProcess::ExecProcess(*BlueprintDiffGit::GetExecutable(),
				*lArguments, &lExit, &lOutput, &lError) && lExit == 0);
		};
		if (!lGit(TEXT("init --initial-branch=main")) || !lGit(TEXT("add -- M_Fixture.uasset")) || !lGit(TEXT("commit -m Baseline")))
			return;

		lExpression->R = 0.75f;
		const auto * lOriginalNode = lExpression->GraphNode.Get();
		const auto * lOriginalGraph = lMaterial->MaterialGraph.Get();
		const TSharedPtr<SBlueprintDiffEdit> lDiff = OpenMaterialFixture(*this, lMaterial.Get());
		ON_SCOPE_EXIT { CloseMaterialFixture(lDiff, lMaterial.Get()); };
		if (!TestTrue(TEXT("Material Diff opens in the original editor tab"), lDiff.IsValid()))
			return;
		const auto lEditor = lDiff->m_MaterialEditor.Pin();
		const UMaterial * const lPreview = CastChecked<UMaterial>(lEditor->GetMaterialInterface());
		auto * const lPreviewExpression = CastChecked<UMaterialExpressionConstant>(lPreview->GetExpressions()[0]);
		if (!TestNotNull(TEXT("The native working graph contains the expression"), lPreviewExpression->GraphNode.Get()))
			return;
		lPreviewExpression->GraphNode->NodePosX += 256;

		lDiff->DoStartMasterComparison();
		if (!TestTrue(TEXT("Git snapshot completed"), lDiff->m_RevisionRequest.IsValid()
			&& lDiff->m_RevisionRequest.WaitFor(FTimespan::FromSeconds(12))))
			return;
		lDiff->Tick(FGeometry(), 0.0, 0.0f);
		lDiff->SlatePrepass(1.0f);

		const auto lControls = lDiff->m_Splitters[SBlueprintDiffEdit::RevisionSplit]->GetChildren()->GetChildAt(0);
		TestEqual(TEXT("The material shares the revision header"), lControls->GetTag(), FName(TEXT("BlueprintDiffEditRevisionControls")));
		const auto * const lHeader = lControls->GetChildren()->GetChildAt(0)->GetChildren();
		TestTrue(TEXT("The revision header includes the shared Stage button"), lHeader->Num() == 3
			&& lHeader->GetChildAt(1)->GetTag() == FName(TEXT("BlueprintDiffStageCurrentFile")));
		const auto * const lGraph = lDiff->m_Graphs.FindByPredicate([](const auto & aRow)
		{
			return aRow->Section == EBlueprintDiffSection::Graph;
		});
		if (!TestTrue(TEXT("A material graph has a row in the common section list"), lGraph != nullptr))
			return;
		lDiff->DoSelectGraph(*lGraph, ESelectInfo::OnNavigation);
		TestTrue(TEXT("Both material graphs are shown"), lDiff->m_RevisionGraphEditor.IsValid() && lDiff->m_LockedWorkingEditor.IsValid());
		const int32 lProperty = lDiff->m_Changes.IndexOfByPredicate([](const auto & aChange)
		{
			return aChange->Tooltip.ToString().Contains(TEXT("0.25")) && aChange->Tooltip.ToString().Contains(TEXT("0.75"));
		});
		const int32 lMoved = lDiff->m_Changes.IndexOfByPredicate([](const auto & aChange)
		{
			return aChange->Label.ToString().StartsWith(TEXT("Moved "));
		});
		const bool lHasProperty = TestTrue(TEXT("The material value change shows both values"), lProperty != INDEX_NONE);
		const bool lHasMovement = TestTrue(TEXT("The material graph lists the node movement"), lMoved != INDEX_NONE);
		if (lHasProperty && lHasMovement)
			TestTrue(TEXT("The material value change is listed before node movement"), lMoved > lProperty);
		else
		{
			for (const auto & lChange : lDiff->m_Changes)
				AddInfo(FString::Printf(TEXT("Graph change: %s (%s)"), *lChange->Label.ToString(), *lChange->Tooltip.ToString()));
		}
		TestTrue(TEXT("Working expression and graph stay untouched"), lExpression->GraphNode.Get() == lOriginalNode
			&& lMaterial->MaterialGraph.Get() == lOriginalGraph && lExpression->R == 0.75f);
	});

	It("Edits the native working Material graph alongside a revision", [this]
	{
		const TStrongObjectPtr<UMaterial> lRevision(NewObject<UMaterial>());
		UPackage * const lPackage = CreatePackage(*FString::Printf(TEXT("/Game/MaterialEditorDiff_%s"), *FGuid::NewGuid().ToString()));
		// Apply reconstructs the original UObject at the same address. The native editor keeps it alive.
		UMaterial * const lMaterial = NewObject<UMaterial>(lPackage, *FPackageName::GetLongPackageAssetName(lPackage->GetName()),
			RF_Public | RF_Standalone);
		ON_SCOPE_EXIT { lPackage->SetDirtyFlag(false); };

		const TSharedPtr<SBlueprintDiffEdit> lDiff = OpenMaterialFixture(*this, lMaterial);
		ON_SCOPE_EXIT { CloseMaterialFixture(lDiff, lMaterial); };
		if (!TestTrue(TEXT("Material Diff hosted in the native material editor"), lDiff.IsValid()))
			return;
		const TSharedPtr<IMaterialEditor> lEditor = lDiff->m_MaterialEditor.Pin();
		const TSharedPtr<SDockTab> lTab = lDiff->m_HostTab.Pin();
		const TSharedPtr<SWidget> lNativeContent = lDiff->m_OriginalContent;

		lDiff->m_RevisionAsset.Reset(lRevision.Get());
		lDiff->DoRebuildGraphList();
		UMaterial * const lPreview = Cast<UMaterial>(lEditor->GetMaterialInterface());
		if (!TestTrue(TEXT("The working material is the native preview"), lPreview && lPreview != lMaterial))
			return;
		TestFalse(TEXT("An unchanged material graph has no historical graph panel"), lDiff->m_RevisionGraphEditor.IsValid());

		UMaterialExpression * const lNode = lEditor->CreateNewMaterialExpression(UMaterialExpressionConstant::StaticClass(),
			FVector2D(200, 150), true, false, lPreview->MaterialGraph);
		TestNotNull(TEXT("Native editor created a working expression"), lNode);
		TestEqual(TEXT("Original asset unchanged before Apply"), lMaterial->GetExpressions().Num(), 0);
		TestEqual(TEXT("Revision remains unchanged"), lRevision->GetExpressions().Num(), 0);
		TestTrue(TEXT("Editing scheduled a comparison refresh"), lDiff->m_RefreshAt > 0);
		lDiff->m_RefreshAt = 1;
		lDiff->Tick(FGeometry(), 0.0, 0.0f);
		const auto * const lGraph = lDiff->m_Graphs.FindByPredicate([](const auto & aRow)
		{
			return aRow->Section == EBlueprintDiffSection::Graph;
		});
		if (!TestTrue(TEXT("The live change creates a graph section"), lGraph != nullptr))
			return;
		lDiff->DoSelectGraph(*lGraph, ESelectInfo::OnNavigation);
		const TSharedPtr<SGraphEditor> lWorking = lDiff->m_LockedWorkingEditor.Pin();
		if (!TestTrue(TEXT("The working pane is the native preview graph"),
			lWorking && lWorking->GetCurrentGraph() == lPreview->MaterialGraph.Get() && lWorking->GetGraphPanel()))
			return;
		TestTrue(TEXT("Historical pane is read-only"),
			lDiff->m_RevisionGraphEditor && !lDiff->m_RevisionGraphEditor->GetGraphPanel()->IsGraphEditable());
		TestTrue(TEXT("The native right panel remains editable"), lWorking->GetGraphPanel()->IsGraphEditable());
		const auto * const lChange = lDiff->m_Changes.FindByPredicate([lNode](const auto & aChange)
		{
			return lNode && aChange->WorkingNode == lNode->GraphNode->NodeGuid && !aChange->RevisionNode.IsValid();
		});
		if (TestTrue(TEXT("The unapplied expression appears in the shared change list"), lChange != nullptr))
		{
			lWorking->ClearSelectionSet();
			lDiff->m_ChangeList->Private_OnItemClicked(*lChange);
			TestTrue(TEXT("Selecting the change selects the node in the native editor"),
				lWorking->GetSelectedNodes().Contains(lNode->GraphNode.Get()));
		}
		TestTrue(TEXT("The live graph displays the diff outlines"),
			BlueprintDiffGraphPanel::GetResults(*lWorking->GetGraphPanel()) == lDiff->m_NodeHighlights);
		TestTrue(TEXT("The native Apply command succeeds"), lEditor->GetToolkitCommands()->TryExecuteAction(FMaterialEditorCommands::Get().Apply.ToSharedRef()));
		TestEqual(TEXT("Apply updates the actual material"), lMaterial->GetExpressions().Num(), 1);
		TestTrue(TEXT("The diff remains attached to the material after Apply"), lDiff->m_WorkingAsset.Get() == lMaterial);

		lDiff->Close();
		TestTrue(TEXT("Close Diff restores the original editor widget"), lTab && lTab->GetContent() == lNativeContent.ToSharedRef());
		TestFalse(TEXT("Close Diff removes the outlines from the normal editor"),
			BlueprintDiffGraphPanel::GetResults(*lWorking->GetGraphPanel()).IsValid());
	});

	It("Refreshes overrides edited by the native Material Instance editor", [this]
	{
		const TStrongObjectPtr<UMaterialInstanceConstant> lRevision(NewObject<UMaterialInstanceConstant>());
		UPackage * const lPackage = CreatePackage(*FString::Printf(TEXT("/Game/MaterialInstanceDiff_%s"), *FGuid::NewGuid().ToString()));
		const TStrongObjectPtr<UMaterialInstanceConstant> lMaterial(NewObject<UMaterialInstanceConstant>(lPackage,
			*FPackageName::GetLongPackageAssetName(lPackage->GetName()), RF_Public | RF_Standalone));
		ON_SCOPE_EXIT { lPackage->SetDirtyFlag(false); };
		lMaterial->SetParentEditorOnly(UMaterial::GetDefaultMaterial(MD_Surface));
		lRevision->SetParentEditorOnly(lMaterial->Parent);

		const TSharedPtr<SBlueprintDiffEdit> lDiff = OpenMaterialFixture(*this, lMaterial.Get());
		ON_SCOPE_EXIT { CloseMaterialFixture(lDiff, lMaterial.Get()); };
		if (!TestTrue(TEXT("Diff hosted in the native Material Instance editor"), lDiff.IsValid()))
			return;
		lDiff->m_RevisionAsset.Reset(lRevision.Get());
		lDiff->DoRebuildGraphList();
		TestFalse(TEXT("Instances have no local graph"), lDiff->m_RevisionGraphEditor.IsValid() || lDiff->m_LockedWorkingEditor.IsValid());

		const TSharedPtr<IMaterialEditor> lEditor = lDiff->m_MaterialEditor.Pin();
		const auto * lObjects = lEditor->GetObjectsCurrentlyBeingEdited();
		UObject * const * lProxy = lObjects->FindByPredicate([](const UObject * aObject) { return aObject->IsA<UMaterialEditorInstanceConstant>(); });
		if (!TestNotNull(TEXT("Native editor has an instance parameter proxy"), lProxy))
			return;

		UMaterialEditorInstanceConstant * const lSettings = CastChecked<UMaterialEditorInstanceConstant>(*lProxy);
		FProperty * const lProperty = FindFProperty<FProperty>(UMaterialEditorInstanceConstant::StaticClass(),
			GET_MEMBER_NAME_CHECKED(UMaterialEditorInstanceConstant, BasePropertyOverrides));
		lSettings->PreEditChange(lProperty);
		lSettings->BasePropertyOverrides.bOverride_OpacityMaskClipValue = true;
		lSettings->BasePropertyOverrides.OpacityMaskClipValue = 0.875f;
		FPropertyChangedEvent lEvent(lProperty);
		lSettings->PostEditChangeProperty(lEvent);
		TestEqual(TEXT("Native edit updates the working instance"), lMaterial->BasePropertyOverrides.OpacityMaskClipValue, 0.875f);
		TestFalse(TEXT("Revision has no override"), lRevision->BasePropertyOverrides.bOverride_OpacityMaskClipValue);
		TestTrue(TEXT("Instance edit scheduled a comparison refresh"), lDiff->m_RefreshAt > 0);
		lDiff->m_RefreshAt = 1;
		lDiff->Tick(FGeometry(), 0.0, 0.0f);
		const auto * const lChange = lDiff->m_Changes.FindByPredicate([](const auto & aChange)
		{
			return aChange->WorkingValue.ToString().Contains(TEXT("0.875"));
		});
		if (TestTrue(TEXT("New instance override appears in the diff"), lChange != nullptr))
		{
			lDiff->m_ChangeList->SetSelection(*lChange, ESelectInfo::OnNavigation);
			TestTrue(TEXT("The instance value uses the shared settings pane"), lDiff->m_ActiveSetting == *lChange
				&& lDiff->m_SettingComparison && lDiff->m_SelectedGraph->Section == EBlueprintDiffSection::Settings);
		}
	});
}

#endif
