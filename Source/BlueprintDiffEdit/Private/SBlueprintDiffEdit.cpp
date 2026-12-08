#include "SBlueprintDiffEdit.h"

#include "BlueprintDiffGraphPanel.h"

#include "BlueprintDiffFunction.h"
#include "Async/Async.h"
#include "BlueprintEditor.h"
#include "BlueprintEditorModule.h"
#include "BlueprintEditorTabs.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Widget.h"
#include "DiffUtils.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphUtilities.h"
#include "Editor.h"
#include "Engine/Blueprint.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/Commands/UICommandList.h"
#include "Framework/Docking/TabManager.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "GraphDiffControl.h"
#include "GraphEditor.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformApplicationMisc.h"
#include "IDetailsView.h"
#include "IMaterialEditor.h"
#include "ISourceControlModule.h"
#include "ISourceControlRevision.h"
#include "ISourceControlState.h"
#include "ISinglePropertyView.h"
#include "K2Node_FunctionEntry.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "MaterialDiffModel.h"
#include "MaterialEditor/MaterialEditorInstanceConstant.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Modules/ModuleManager.h"
#include "PreviewScene.h"
#include "PropertyEditorModule.h"
#include "Settings/WidgetDesignerSettings.h"
#include "SMyBlueprint.h"
#include "SourceControlOperations.h"
#include "Styling/AppStyle.h"
#include "UObject/Linker.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SDPIScaler.h"
#include "Widgets/Layout/SScaleBox.h"
#include "Widgets/Layout/SSplitter.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Views/STableRow.h"
#include "WidgetBlueprint.h"
#include "WidgetBlueprintEditor.h"
#include "WidgetBlueprintEditorUtils.h"

#define LOCTEXT_NAMESPACE "BlueprintDiffEdit"

struct FBlueprintDiffRevision
{
	TOptional<FBlueprintDiffGitRevision> Git;
	TSharedPtr<ISourceControlRevision> Provider;
};

struct FBlueprintDiffSnapshot
{
	~FBlueprintDiffSnapshot()
	{
		if (!Filename.IsEmpty())
			IFileManager::Get().Delete(*Filename, false, true, true);
	}

	FString Filename;
	FString SourceFilename;
	FBlueprintDiffCommit Commit;
	TSharedPtr<const FBlueprintDiffRevision> Revision;
	FText Error;
};

namespace
{
	const FName DESIGNER_MODE(TEXT("DesignerName"));
	const FName GRAPH_MODE(TEXT("GraphName"));

	constexpr TCHAR LAYOUT_SECTION[] = TEXT("BlueprintDiffEdit.Layout");
	constexpr TCHAR WORKING_TAB_SECTION[] = TEXT("BlueprintDiffEdit.WorkingTab");
	constexpr TCHAR DIFF_TAB_SECTION[] = TEXT("BlueprintDiffEdit.DiffTab");
	constexpr const TCHAR * PANE_SIZE_KEYS[] = {
		TEXT("DiffWidth"), TEXT("FunctionsWidth"), TEXT("RevisionControlsHeight"), TEXT("FunctionsHeight")
	};
	constexpr float DEFAULT_PANE_SIZES[] = { 0.43f, 0.40f, 0.18f, 0.54f };
	TMulticastDelegate<void(int32, float)> OnPaneSizeChanged;

	float GetSavedPaneSize(int32 aSplit)
	{
		float lSaved = 0.0f;
		if (GConfig->GetFloat(LAYOUT_SECTION, PANE_SIZE_KEYS[aSplit], lSaved, GEditorPerProjectIni)
			&& FMath::IsFinite(lSaved) && lSaved > 0.0f && lSaved < 1.0f)
		{
			return lSaved;
		}
		return DEFAULT_PANE_SIZES[aSplit];
	}

	bool IsReadyForDiffFocus(const SGraphPanel & aPanel)
	{
		FVector2f lTopLeft, lBottomRight;
		const FVector2f lSize(aPanel.GetTickSpaceGeometry().GetLocalSize());
		return lSize.X > 0.0f && lSize.Y > 0.0f && !aPanel.HasDeferredZoomDestination()
			&& !aPanel.GetZoomTargetRect(lTopLeft, lBottomRight);
	}

	bool GetDiffFocusAnchor(const SGraphPanel * aPanel, const UEdGraphNode * aNode, FVector2f & aAnchor)
	{
		FVector2f lMin, lMax;
		if (!aPanel || !aNode || !aPanel->GetBoundsForNode(aNode, lMin, lMax) || lMax.Y <= lMin.Y)
			return false;

		aAnchor = FVector2f(lMin.X, (lMin.Y + lMax.Y) * 0.5f);
		return true;
	}

	void FocusDiffPanel(SGraphPanel & aPanel, const FVector2f & aAnchor, float aZoom)
	{
		const FVector2f lSize(aPanel.GetTickSpaceGeometry().GetLocalSize());
		const FVector2f lScreenAnchor = lSize * FVector2f(0.20f, 0.50f);
		aPanel.RestoreViewSettings(aAnchor - lScreenAnchor / aZoom, aZoom);
		aPanel.Invalidate(EInvalidateWidgetReason::Paint);
	}

	bool IsGitProvider(FName aProvider)
	{
		return aProvider == TEXT("Git") || aProvider == TEXT("Git LFS 2");
	}

	FBlueprintDiffCommit DescribeHistoryRevision(const FBlueprintDiffRevision & aRevision)
	{
		if (aRevision.Git.IsSet())
			return aRevision.Git->Commit;

		const ISourceControlRevision & lProvider = *aRevision.Provider;
		return { lProvider.GetRevision().Left(12), BlueprintDiffGit::GetSubject(lProvider.GetDescription()),
			lProvider.GetUserName(), lProvider.GetDate().ToString(TEXT("%Y-%m-%d %H:%M")), {} };
	}

	bool IsSameGitRevision(const FBlueprintDiffGitRevision & aFirst, const FBlueprintDiffGitRevision & aSecond)
	{
		return aFirst.CommitId.Equals(aSecond.CommitId, ESearchCase::CaseSensitive)
			&& aFirst.Filename.Equals(aSecond.Filename, ESearchCase::CaseSensitive)
			&& aFirst.Repository.Equals(aSecond.Repository, ESearchCase::CaseSensitive);
	}

	FGuid GetNodeGuid(const UEdGraph * aGraph, const UEdGraphNode * aNode)
	{
		return aNode && aNode->GetGraph() == aGraph ? aNode->NodeGuid : FGuid();
	}

	UEdGraphNode * FindNode(const UEdGraph * aGraph, const FGuid & aGuid)
	{
		if (aGraph && aGuid.IsValid())
		{
			for (UEdGraphNode * const lNode : aGraph->Nodes)
			{
				if (lNode && lNode->NodeGuid == aGuid)
					return lNode;
			}
		}
		return nullptr;
	}

	bool IsSameRootGraph(const FBlueprintGraphPair & aLeft, const FBlueprintGraphPair & aRight)
	{
		return (aLeft.Revision.IsValid() && aLeft.Revision == aRight.Revision)
			|| (aLeft.Working.IsValid() && aLeft.Working == aRight.Working);
	}

	const FBlueprintGraphPair * FindWorkingGraph(const FBlueprintGraphChange & aChange, const UEdGraph * aGraph)
	{
		if (!aGraph)
			return nullptr;
		if (aChange.Root.Working.Get() == aGraph)
			return &aChange.Root;
		return aChange.ChangedChildren.FindByPredicate([aGraph](const FBlueprintGraphPair & aPair)
		{
			return aPair.Working.Get() == aGraph;
		});
	}

	FString GetGraphTabKey(const UEdGraph & aGraph, const UObject & aAsset)
	{
		return aGraph.GraphGuid.IsValid() ? aGraph.GraphGuid.ToString(EGuidFormats::Digits)
			: TEXT("Path:") + aGraph.GetPathName(&aAsset);
	}

	FString GetDiffTabKey(const FBlueprintDiffGraph & aRow, const UObject & aWorking, const UObject & aRevision)
	{
		if (aRow.Section == EBlueprintDiffSection::Settings)
			return TEXT("Settings");
		if (aRow.Section == EBlueprintDiffSection::Widgets)
			return TEXT("Widgets");
		if (aWorking.IsA<UMaterial>())
			return TEXT("MaterialGraph");
		if (const UEdGraph * const lGraph = aRow.Root.Working.Get())
			return GetGraphTabKey(*lGraph, aWorking);
		if (const UEdGraph * const lGraph = aRow.Root.Revision.Get())
			return GetGraphTabKey(*lGraph, aRevision);
		return {};
	}
}

void SBlueprintDiffEdit::Construct(const FArguments & aArgs, const TSharedRef<IBlueprintEditor> & aEditor,
	const TSharedRef<SDockTab> & aHostTab, UBlueprint * aBlueprint)
{
	m_Editor = aEditor;
	m_WorkingAsset = aBlueprint;
	DoRestoreTabs(*aEditor, *aBlueprint);
	m_LastWorkingMode = aEditor->GetCurrentMode();
	m_LastFocusedWorkingGraph = m_LastWorkingMode == DESIGNER_MODE ? nullptr : aEditor->GetFocusedGraph();
	DoConstruct(aArgs, aHostTab, *aBlueprint);
	aBlueprint->OnChanged().AddSP(this, &SBlueprintDiffEdit::DoOnBlueprintChanged);
	aBlueprint->OnCompiled().AddSP(this, &SBlueprintDiffEdit::DoOnBlueprintChanged);
}

void SBlueprintDiffEdit::Construct(const FArguments & aArgs, const TSharedRef<IMaterialEditor> & aEditor,
	const TSharedRef<SDockTab> & aHostTab, UMaterialInterface * aMaterial)
{
	m_MaterialEditor = aEditor;
	m_WorkingAsset = aMaterial;
	m_TabStateKey = aMaterial->GetPathName();
	GConfig->GetString(DIFF_TAB_SECTION, *m_TabStateKey, m_SavedDiffTab, GEditorPerProjectIni);
	DoConstruct(aArgs, aHostTab, *aMaterial);
	FCoreUObjectDelegates::OnObjectPropertyChanged.AddSPLambda(this, [this](UObject * aObject, FPropertyChangedEvent &)
	{
		DoOnObjectModified(aObject);
	});
}

void SBlueprintDiffEdit::DoConstruct(const FArguments & aArgs, const TSharedRef<SDockTab> & aHostTab, UObject & aAsset)
{
	m_HostTab = aHostTab;
	if (FPackageName::TryConvertLongPackageNameToFilename(aAsset.GetOutermost()->GetName(),
		m_Filename, FPackageName::GetAssetPackageExtension()))
		m_Filename = FPaths::ConvertRelativePathToFull(m_Filename);
	else
		m_Filename.Reset();
	m_OriginalContent = aHostTab->GetContent();
	aHostTab->SetContent(SNullWidget::NullWidget);
	m_RevisionCommands = MakeShared<FUICommandList>();
	m_RevisionCommands->MapAction(FGenericCommands::Get().Copy,
		FExecuteAction::CreateSP(this, &SBlueprintDiffEdit::DoCopyRevisionNodes),
		FCanExecuteAction::CreateSP(this, &SBlueprintDiffEdit::CanCopyRevisionNodes));

	const TSharedRef<SWidget> lFunctions =
		SAssignNew(m_GraphList, SListView<FGraphPtr>)
		.Tag("BlueprintDiffEditFunctions")
		.ListItemsSource(&m_Graphs)
		.SelectionMode(ESelectionMode::Single)
		.OnGenerateRow(this, &SBlueprintDiffEdit::DoBuildGraphRow)
		.OnSelectionChanged(this, &SBlueprintDiffEdit::DoSelectGraph)
		.OnMouseButtonClick_Lambda([this](FGraphPtr aGraph)
		{
			// A repeated click has no selection-change notification.
			if (!aGraph || aGraph != m_SelectedGraph)
				return;
			if (aGraph->Section == EBlueprintDiffSection::Graph && aGraph->Root != m_DisplayedGraphs)
				DoSelectGraph(aGraph, ESelectInfo::OnMouseClick);
			else
			{
				DoSelectWorkingFunction(aGraph);
				DoRememberDiffTab();
			}
		})
		.OnContextMenuOpening(this, &SBlueprintDiffEdit::DoBuildGraphMenu);

	const TSharedRef<SBlueprintDiffChanges> lChangedFiles = SNew(SBlueprintDiffChanges)
		.Compact(true)
		.ContextFilename(m_Filename.IsEmpty() ? FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()) : m_Filename)
		.OnOpenAsset(aArgs._OnOpenAsset)
		.OnBeforeReload(aArgs._OnBeforeReload);

	const TSharedRef<SWidget> lRevisionControls =
		SNew(SVerticalBox)
		.Tag("BlueprintDiffEditRevisionControls")
		+ SVerticalBox::Slot().AutoHeight().Padding(2.0f)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1.0f)
			[
				SNew(SComboButton)
				.OnGetMenuContent(this, &SBlueprintDiffEdit::DoBuildRevisionMenu)
				.IsEnabled_Lambda([this] { return !m_Filename.IsEmpty(); })
				.ToolTipText_Lambda([this] { return m_Commit.GetMenuLabel(true); })
				.ButtonContent()
				[
					SNew(STextBlock)
					.OverflowPolicy(ETextOverflowPolicy::Ellipsis)
					.Text_Lambda([this]
					{
						return m_RevisionAsset.IsValid() ? m_Commit.GetMenuLabel(false)
							: LOCTEXT("SelectRevision", "Select a revision");
					})
				]
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4.0f, 0.0f)
			[
				SNew(SButton)
				.Tag("BlueprintDiffStageCurrentFile")
				.Text(LOCTEXT("StageCurrentBlueprint", "Stage"))
				.ToolTipText(LOCTEXT("StageCurrentBlueprintTip", "Stage the saved changes to this asset."))
				.IsEnabled(TAttribute<bool>::Create(TAttribute<bool>::FGetter::CreateSP(lChangedFiles, &SBlueprintDiffChanges::CanStageCurrentFile)))
				.OnClicked(FOnClicked::CreateSP(lChangedFiles, &SBlueprintDiffChanges::StageCurrentFile))
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4.0f, 0.0f)
			[
				SNew(SButton)
				.Text(LOCTEXT("CloseDiff", "Close Diff"))
				.OnClicked(this, &SBlueprintDiffEdit::DoClosePanel)
			]
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(2.0f)
		[
			SNew(STextBlock)
			.Text_Lambda([this] { return m_Status.IsEmpty() ? m_HistoryStatus : m_Status; })
			.Visibility_Lambda([this] { return m_Status.IsEmpty() && m_HistoryStatus.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible; })
			.AutoWrapText(true)
		]
		+ SVerticalBox::Slot().FillHeight(1.0f)
		[
			SAssignNew(m_ChangeList, SListView<FChangePtr>)
			.ListItemsSource(&m_Changes)
			.SelectionMode(ESelectionMode::Single)
			.OnGenerateRow(this, &SBlueprintDiffEdit::DoBuildChangeRow)
			.OnSelectionChanged(this, &SBlueprintDiffEdit::DoFocusChange)
			.OnMouseButtonClick(this, &SBlueprintDiffEdit::DoSelectChangeMember)
			.OnContextMenuOpening(this, &SBlueprintDiffEdit::DoBuildChangeMenu)
		];

	constexpr float HANDLE_SIZE = 5.0f;
	constexpr float HANDLE_HIT_SIZE = 10.0f;
	constexpr float MIN_FUNCTIONS_WIDTH = 176.0f;
	constexpr float MIN_REVISION_WIDTH = 224.0f;
	static_assert(UE_ARRAY_COUNT(PANE_SIZE_KEYS) == PaneSplitCount && UE_ARRAY_COUNT(DEFAULT_PANE_SIZES) == PaneSplitCount);
	const float lOuterSize = GetSavedPaneSize(OuterSplit);
	const float lFunctionsSize = GetSavedPaneSize(FunctionsSplit);
	const float lRevisionSize = GetSavedPaneSize(RevisionSplit);
	const float lChangedFilesSize = GetSavedPaneSize(ChangedFilesSplit);

	ChildSlot
	[
		SAssignNew(m_Splitters[OuterSplit], SSplitter)
		.Orientation(Orient_Horizontal)
		.OnSplitterFinishedResizing(this, &SBlueprintDiffEdit::DoSavePaneSize, OuterSplit)
		.PhysicalSplitterHandleSize(HANDLE_SIZE)
		.HitDetectionSplitterHandleSize(HANDLE_HIT_SIZE)
		+ SSplitter::Slot().Value(lOuterSize).MinSize(MIN_FUNCTIONS_WIDTH + MIN_REVISION_WIDTH + HANDLE_SIZE + 8.0f)
		[
			SNew(SBorder)
			.Padding(4.0f)
			[
				SAssignNew(m_Splitters[FunctionsSplit], SSplitter)
				.Orientation(Orient_Horizontal)
				.OnSplitterFinishedResizing(this, &SBlueprintDiffEdit::DoSavePaneSize, FunctionsSplit)
				.PhysicalSplitterHandleSize(HANDLE_SIZE)
				.HitDetectionSplitterHandleSize(HANDLE_HIT_SIZE)
				+ SSplitter::Slot().Value(lFunctionsSize).MinSize(MIN_FUNCTIONS_WIDTH)
				[
					SAssignNew(m_Splitters[ChangedFilesSplit], SSplitter)
					.Orientation(Orient_Vertical)
					.OnSplitterFinishedResizing(this, &SBlueprintDiffEdit::DoSavePaneSize, ChangedFilesSplit)
					.PhysicalSplitterHandleSize(HANDLE_SIZE)
					.HitDetectionSplitterHandleSize(HANDLE_HIT_SIZE)
					+ SSplitter::Slot().Value(lChangedFilesSize).MinSize(64.0f)
					[
						lFunctions
					]
					+ SSplitter::Slot().Value(1.0f - lChangedFilesSize).MinSize(128.0f)
					[
						lChangedFiles
					]
				]
				+ SSplitter::Slot().Value(1.0f - lFunctionsSize).MinSize(MIN_REVISION_WIDTH)
				[
					SAssignNew(m_Splitters[RevisionSplit], SSplitter)
					.Orientation(Orient_Vertical)
					.OnSplitterFinishedResizing(this, &SBlueprintDiffEdit::DoSavePaneSize, RevisionSplit)
					.PhysicalSplitterHandleSize(HANDLE_SIZE)
					.HitDetectionSplitterHandleSize(HANDLE_HIT_SIZE)
					+ SSplitter::Slot().Value(lRevisionSize).MinSize(72.0f)
					[
						lRevisionControls
					]
					+ SSplitter::Slot().Value(1.0f - lRevisionSize).MinSize(110.0f)
					[
						SAssignNew(m_RevisionGraphBox, SBox)
						.Tag("BlueprintDiffEditBaselinePreview")
					]
				]
			]
		]
		+ SSplitter::Slot().Value(1.0f - lOuterSize).MinSize(320.0f)
		[
			SAssignNew(m_WorkingEditorBox, SBox)
			[
				m_OriginalContent.ToSharedRef()
			]
		]
	];

	OnPaneSizeChanged.AddSP(this, &SBlueprintDiffEdit::DoApplyPaneSize);
	FCoreUObjectDelegates::OnObjectModified.AddSP(this, &SBlueprintDiffEdit::DoOnObjectModified);
	FCoreUObjectDelegates::OnObjectTransacted.AddSP(this, &SBlueprintDiffEdit::DoOnObjectTransacted);
	DoBuildRevisionGraph(nullptr);
	if (!m_Filename.IsEmpty())
		DoUpdateHistory();
	else
		m_Status = LOCTEXT("NoPackageFile", "The working asset does not have a source-controlled package path.");
}

SBlueprintDiffEdit::~SBlueprintDiffEdit()
{
	DoClearSettingComparison();
	DoFlushTabs();
	DoCancelGitHistory();
	DoCancelRevision();
	DoCancelPendingFocus();
	OnPaneSizeChanged.RemoveAll(this);
	DoSetGraphLock(nullptr);
	DoSetWorkingGraphEditor(nullptr);
	FCoreUObjectDelegates::OnObjectModified.RemoveAll(this);
	FCoreUObjectDelegates::OnObjectPropertyChanged.RemoveAll(this);
	FCoreUObjectDelegates::OnObjectTransacted.RemoveAll(this);
	if (UBlueprint * const lBlueprint = Cast<UBlueprint>(m_WorkingAsset.Get()))
	{
		lBlueprint->OnChanged().RemoveAll(this);
		lBlueprint->OnCompiled().RemoveAll(this);
	}
	if (UEdGraph * const lGraph = m_WatchedWorkingGraph.Get())
		lGraph->RemoveOnGraphChangedHandler(m_GraphChangedHandle);
}

bool SBlueprintDiffEdit::IsHostedBy(const SDockTab * aTab) const
{
	return m_HostTab.Pin().Get() == aTab;
}

bool SBlueprintDiffEdit::IsEditingAnyFile(const TArray<FString> & aFiles) const
{
	return aFiles.ContainsByPredicate([this](const FString & aFile)
	{
		return FPaths::IsSamePath(m_Filename, aFile);
	});
}

void SBlueprintDiffEdit::Close()
{
	const TSharedRef<SWidget> lKeepAlive = AsShared();
	DoClearSettingComparison();
	++m_HistoryGeneration;
	DoCancelGitHistory();
	DoCancelRevision();
	DoCancelPendingFocus();
	DoSetGraphLock(nullptr);
	DoSetWorkingGraphEditor(nullptr);
	const TSharedPtr<SDockTab> lTab = m_HostTab.Pin();
	if (lTab && &lTab->GetContent().Get() == this)
	{
		if (const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin())
			DoRememberWorkingTab(*lEditor);
		DoFlushTabs();
		m_WorkingEditorBox->SetContent(SNullWidget::NullWidget);
		lTab->SetContent(m_OriginalContent.ToSharedRef());
	}
	m_HostTab.Reset();
	m_OriginalContent.Reset();
	m_RefreshAt = 0.0;
}

void SBlueprintDiffEdit::DoRestoreTabs(IBlueprintEditor & aEditor, const UBlueprint & aBlueprint)
{
	if (aEditor.GetToolkitFName() == TEXT("WidgetBlueprintEditor") && aEditor.GetCurrentMode() != GRAPH_MODE)
		static_cast<FBlueprintEditor &>(aEditor).SetCurrentMode(GRAPH_MODE);

	m_TabStateKey = aBlueprint.GetPathName();
	GConfig->GetString(DIFF_TAB_SECTION, *m_TabStateKey, m_SavedDiffTab, GEditorPerProjectIni);
	GConfig->GetString(WORKING_TAB_SECTION, *m_TabStateKey, m_SavedWorkingTab, GEditorPerProjectIni);
	if (m_SavedWorkingTab.IsEmpty())
		return;

	TArray<UEdGraph *> lGraphs;
	aBlueprint.GetAllGraphs(lGraphs);
	for (UEdGraph * const lGraph : lGraphs)
	{
		if (!IsValid(lGraph) || !lGraph->IsIn(&aBlueprint) || GetGraphTabKey(*lGraph, aBlueprint) != m_SavedWorkingTab)
			continue;
		if (aEditor.GetFocusedGraph() == lGraph || aEditor.OpenGraphAndBringToFront(lGraph, false))
			return;
	}
	m_SavedWorkingTab.Reset();
}

SBlueprintDiffEdit::FGraphPtr SBlueprintDiffEdit::DoTakeSavedDiffTab(TConstArrayView<FGraphPtr> aRows)
{
	if (!m_RestoreDiffTab || aRows.IsEmpty())
		return nullptr;
	m_RestoreDiffTab = false;

	const UObject * const lWorking = m_WorkingAsset.Get();
	const UObject * const lRevision = m_RevisionAsset.Get();
	if (m_SavedDiffTab.IsEmpty() || !lWorking || !lRevision)
		return nullptr;

	const FGraphPtr * const lSaved = aRows.FindByPredicate([&](const FGraphPtr & aRow)
	{
		return GetDiffTabKey(*aRow, *lWorking, *lRevision) == m_SavedDiffTab;
	});
	return lSaved ? *lSaved : nullptr;
}

void SBlueprintDiffEdit::DoRememberWorkingTab(const IBlueprintEditor & aEditor)
{
	m_LastWorkingMode = aEditor.GetCurrentMode();
	m_LastFocusedWorkingGraph = m_LastWorkingMode == DESIGNER_MODE ? nullptr : aEditor.GetFocusedGraph();
	const UBlueprint * const lBlueprint = Cast<UBlueprint>(m_WorkingAsset.Get());
	const UEdGraph * const lGraph = m_LastFocusedWorkingGraph.Get();
	if (lBlueprint && lGraph && lGraph->IsIn(lBlueprint))
		DoSaveTab(WORKING_TAB_SECTION, m_SavedWorkingTab, GetGraphTabKey(*lGraph, *lBlueprint));
}

void SBlueprintDiffEdit::DoRememberDiffTab()
{
	const UObject * const lWorking = m_WorkingAsset.Get();
	const UObject * const lRevision = m_RevisionAsset.Get();
	if (m_SelectedGraph && lWorking && lRevision)
		DoSaveTab(DIFF_TAB_SECTION, m_SavedDiffTab, GetDiffTabKey(*m_SelectedGraph, *lWorking, *lRevision));
}

void SBlueprintDiffEdit::DoSaveTab(const TCHAR * aSection, FString & aSavedTab, FString aTab)
{
	if (aTab.IsEmpty() || aTab == aSavedTab)
		return;

	aSavedTab = MoveTemp(aTab);
	GConfig->SetString(aSection, *m_TabStateKey, *aSavedTab, GEditorPerProjectIni);
	m_TabStateDirty = true;
}

void SBlueprintDiffEdit::DoFlushTabs()
{
	if (m_TabStateDirty && GConfig)
		GConfig->Flush(false, GEditorPerProjectIni);
	m_TabStateDirty = false;
}

FReply SBlueprintDiffEdit::DoClosePanel()
{
	Close();
	return FReply::Handled();
}

void SBlueprintDiffEdit::DoUpdateHistory(bool aForce)
{
	if (m_Filename.IsEmpty())
		return;

	ISourceControlModule & lSourceControl = ISourceControlModule::Get();
	ISourceControlProvider & lProvider = lSourceControl.GetProvider();
	const FName lName = lProvider.GetName();
	const bool lAvailable = lSourceControl.IsEnabled() && lProvider.IsAvailable();
	if (!aForce && lName == m_HistoryProvider && lAvailable == m_HistoryAvailable && m_HistoryGeneration != 0)
		return;

	++m_HistoryGeneration;
	DoCancelGitHistory();
	m_HistoryProvider = lName;
	m_HistoryAvailable = lAvailable;
	m_Revisions.Reset();
	if (!aForce && m_RevisionRequest.IsValid() && !m_RequestingMaster)
	{
		DoCancelRevision();
		m_Status = FText::GetEmpty();
		m_RevisionWasRequested = m_RevisionAsset.IsValid();
	}
	m_HistoryStatus = LOCTEXT("LoadingHistory", "Loading revision history…");
	if (!lAvailable || IsGitProvider(lName))
		DoStartGitHistory();
	else
		DoStartProviderHistory();
}

void SBlueprintDiffEdit::DoStartGitHistory()
{
	TPromise<TOptional<FBlueprintDiffGitRevision>> lLatest;
	m_LatestGitRevision = lLatest.GetFuture();
	m_CancelGitHistory = MakeShared<TAtomic<bool>>(false);
	m_GitHistoryRequest = Async(EAsyncExecution::ThreadPool,
		[lExecutable = BlueprintDiffGit::GetExecutable(), lFilename = m_Filename,
			lCancellation = m_CancelGitHistory, lLatest = MoveTemp(lLatest), lPreload = !m_RevisionWasRequested]() mutable
		{
			return BlueprintDiffGit::ReadFileHistory(lExecutable, lFilename,
				[&lLatest](TOptional<FBlueprintDiffGitRevision> aRevision) { lLatest.SetValue(MoveTemp(aRevision)); },
				lCancellation.Get(), lPreload);
		});
}

void SBlueprintDiffEdit::DoCancelGitHistory()
{
	if (m_CancelGitHistory)
		m_CancelGitHistory->Store(true);
	m_CancelGitHistory.Reset();
	m_LatestGitRevision.Reset();
	m_GitHistoryRequest.Reset();
}

void SBlueprintDiffEdit::DoProcessGitHistory()
{
	if (m_LatestGitRevision.IsReady())
	{
		TOptional<FBlueprintDiffGitRevision> lLatest = m_LatestGitRevision.Consume();
		if (lLatest.IsSet())
		{
			const FRevisionPtr lRevision = MakeShared<FBlueprintDiffRevision>(
				FBlueprintDiffRevision{ MoveTemp(lLatest), nullptr });
			m_Revisions.Add(lRevision);
			if (!m_RevisionWasRequested)
				DoRequestRevision(lRevision);
		}
	}

	if (!m_GitHistoryRequest.IsReady())
		return;

	FBlueprintDiffFileHistory lHistory = m_GitHistoryRequest.Consume();
	m_CancelGitHistory.Reset();
	if (lHistory.bUseProvider)
	{
		if (!lHistory.Error.IsEmpty())
			UE_LOG(LogTemp, Verbose, TEXT("Blueprint Diff is using provider history: %s"), *lHistory.Error.ToString());
		if (m_HistoryAvailable)
			DoStartProviderHistory();
		else
			m_HistoryStatus = LOCTEXT("SourceControlUnavailable",
				"Git history is unavailable. Connect Revision Control to load revision history.");
		return;
	}

	TArray<FRevisionPtr> lRevisions;
	lRevisions.Reserve(lHistory.Revisions.Num());
	for (FBlueprintDiffGitRevision & lGit : lHistory.Revisions)
	{
		lRevisions.Add(MakeShared<FBlueprintDiffRevision>(
			FBlueprintDiffRevision{ MoveTemp(lGit), nullptr }));
	}
	DoSetHistory(MoveTemp(lRevisions));
}

void SBlueprintDiffEdit::DoSetHistory(TArray<FRevisionPtr> aRevisions)
{
	m_Revisions = MoveTemp(aRevisions);
	m_HistoryStatus = m_Revisions.IsEmpty() ? LOCTEXT("NoHistory", "This asset has no revisions in the available history.")
		: FText::GetEmpty();
	if (!m_RevisionWasRequested && !m_Revisions.IsEmpty())
		DoRequestRevision(m_Revisions[0]);
}

void SBlueprintDiffEdit::DoStartProviderHistory()
{
	ISourceControlProvider & lProvider = ISourceControlModule::Get().GetProvider();
	const TSharedRef<FUpdateStatus> lOperation = ISourceControlOperation::Create<FUpdateStatus>();
	lOperation->SetUpdateHistory(true);
	if (lProvider.Execute(lOperation, m_Filename, EConcurrency::Asynchronous,
		FSourceControlOperationComplete::CreateSP(this, &SBlueprintDiffEdit::DoReceiveHistory, lProvider.GetName(), m_HistoryGeneration))
		!= ECommandResult::Succeeded)
	{
		m_HistoryStatus = LOCTEXT("HistoryFailed", "Unable to load revision history for this asset.");
	}
}

void SBlueprintDiffEdit::DoReceiveHistory(const FSourceControlOperationRef &, ECommandResult::Type aResult,
	FName aProvider, uint32 aHistoryGeneration)
{
	ISourceControlProvider & lProvider = ISourceControlModule::Get().GetProvider();
	if (aHistoryGeneration != m_HistoryGeneration || lProvider.GetName() != aProvider || !lProvider.IsAvailable())
		return;
	if (aResult != ECommandResult::Succeeded)
	{
		m_HistoryStatus = LOCTEXT("HistoryFailed", "Unable to load revision history for this asset.");
		return;
	}

	TArray<FRevisionPtr> lRevisions;
	const FSourceControlStatePtr lState = lProvider.GetState(m_Filename, EStateCacheUsage::Use);
	if (lState)
	{
		for (int lIndex = 0; lIndex < lState->GetHistorySize(); ++lIndex)
		{
			if (TSharedPtr<ISourceControlRevision> lRevision = lState->GetHistoryItem(lIndex))
			{
				lRevisions.Add(MakeShared<FBlueprintDiffRevision>(
					FBlueprintDiffRevision{ {}, MoveTemp(lRevision) }));
			}
		}
	}
	DoSetHistory(MoveTemp(lRevisions));
}

TSharedRef<SWidget> SBlueprintDiffEdit::DoBuildRevisionMenu()
{
	FMenuBuilder lMenu(true, nullptr);
	lMenu.AddMenuEntry(LOCTEXT("CompareMaster", "Compare with default branch"),
		LOCTEXT("CompareMasterTip", "Compare the working asset with the Git default branch."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateSP(this, &SBlueprintDiffEdit::DoStartMasterComparison)));
	if (!m_Filename.IsEmpty())
	{
		lMenu.AddMenuEntry(LOCTEXT("RefreshHistory", "Refresh Revision History"), FText::GetEmpty(), FSlateIcon(),
			FUIAction(FExecuteAction::CreateSP(this, &SBlueprintDiffEdit::DoUpdateHistory, true)));
	}
	if (!m_Revisions.IsEmpty())
		lMenu.AddMenuSeparator();

	for (const FRevisionPtr & lRevision : m_Revisions)
	{
		const FBlueprintDiffCommit lCommit = DescribeHistoryRevision(*lRevision);
		lMenu.AddMenuEntry(lCommit.GetMenuLabel(true),
			FText::FromString(lRevision->Git ? lRevision->Git->Description : lRevision->Provider->GetDescription()), FSlateIcon(),
			FUIAction(FExecuteAction::CreateSP(this, &SBlueprintDiffEdit::DoLoadRevision, lRevision)));
	}
	return lMenu.MakeWidget();
}

void SBlueprintDiffEdit::DoLoadRevision(FRevisionPtr aRevision)
{
	DoUpdateHistory();
	const FRevisionPtr * const lRevision = m_Revisions.FindByPredicate([&aRevision](const FRevisionPtr & aEntry)
	{
		return aEntry == aRevision || (aEntry->Git && aRevision->Git && IsSameGitRevision(*aEntry->Git, *aRevision->Git));
	});
	if (lRevision)
		DoRequestRevision(*lRevision);
}

void SBlueprintDiffEdit::DoStartMasterComparison()
{
	DoRequestRevision(nullptr);
}

void SBlueprintDiffEdit::DoCancelRevision()
{
	if (m_CancelRevision)
		m_CancelRevision->Store(true);
	m_CancelRevision.Reset();
	m_RevisionRequest.Reset();
}

void SBlueprintDiffEdit::DoRequestRevision(FRevisionPtr aRevision)
{
	if (!m_WorkingAsset.IsValid())
		return;
	DoCancelRevision();
	m_RevisionWasRequested = true;
	m_RequestingMaster = !aRevision.IsValid();
	if (aRevision && (m_Revision == aRevision || (m_Revision && aRevision->Git && m_Revision->Git
		&& IsSameGitRevision(*aRevision->Git, *m_Revision->Git))))
	{
		m_Status = FText::GetEmpty();
		return;
	}

	m_Status = m_RequestingMaster ? LOCTEXT("LoadingMaster", "Reading the asset from the default branch…")
		: LOCTEXT("LoadingRevision", "Reading the selected revision…");
	m_CancelRevision = MakeShared<TAtomic<bool>>(false);
	const bool lUseGit = m_RequestingMaster || IsGitProvider(m_HistoryProvider) || (aRevision && aRevision->Git.IsSet());
	const TSharedPtr<ISourceControlRevision> lProviderRevision = aRevision ? aRevision->Provider : nullptr;
	const FString lRevisionFilename = lProviderRevision ? lProviderRevision->GetFilename() : FString();
	const FString lRevisionId = lProviderRevision ? lProviderRevision->GetRevision() : FString();
	const FBlueprintDiffCommit lCommit = aRevision ? DescribeHistoryRevision(*aRevision) : FBlueprintDiffCommit();
	const FString lDirectory = FPaths::ConvertRelativePathToFull(FPaths::DiffDir());
	m_RevisionRequest = Async(EAsyncExecution::ThreadPool,
		[lExecutable = lUseGit ? BlueprintDiffGit::GetExecutable() : FString(), lWorking = m_Filename,
			lRevisionFilename, lRevisionId, lCommit, lDirectory, lUseGit, lProviderRevision,
			lCancelled = m_CancelRevision, lRevision = MoveTemp(aRevision)]
		{
			const TSharedPtr<FBlueprintDiffSnapshot> lSnapshot = MakeShared<FBlueprintDiffSnapshot>();
			if (lCancelled->Load())
				return lSnapshot;

			lSnapshot->Commit = lCommit;
			lSnapshot->Revision = lRevision;
			lSnapshot->SourceFilename = lWorking;
			IFileManager::Get().MakeDirectory(*lDirectory, true);
			lSnapshot->Filename = FPaths::CreateTempFilename(*lDirectory, TEXT("temp-blueprint-diff-edit-revision-"), TEXT(".uasset"));
			if (lUseGit)
			{
				FBlueprintDiffMaster lResult;
				if (!lRevision)
					lResult = BlueprintDiffGit::ReadMaster(lExecutable, lWorking, lCancelled.Get(), &lSnapshot->Filename);
				else if (lRevision->Git)
					lResult = BlueprintDiffGit::ReadHistoryEntry(lExecutable, *lRevision->Git, lCancelled.Get(), &lSnapshot->Filename);
				else
					lResult = BlueprintDiffGit::ReadHistory(lExecutable, lWorking, lRevisionFilename, lRevisionId, lCancelled.Get(), &lSnapshot->Filename);
				if (!lResult.Error.IsEmpty())
					lSnapshot->Error = MoveTemp(lResult.Error);
				else if (!lCancelled->Load())
				{
					if (!lRevision)
						lSnapshot->Commit = MoveTemp(lResult.Commit);
					lSnapshot->SourceFilename = MoveTemp(lResult.SourceFilename);
				}
			}
			else
			{
				FString lOutput = lSnapshot->Filename;
				if (!lProviderRevision->Get(lOutput, EConcurrency::Asynchronous) || lOutput != lSnapshot->Filename)
					lSnapshot->Error = LOCTEXT("ProviderRevisionFailed", "Revision Control could not write the requested revision to its temporary file.");
				if (!FPaths::IsRelative(lRevisionFilename))
					lSnapshot->SourceFilename = lRevisionFilename;
			}
			return lSnapshot;
		});
}

void SBlueprintDiffEdit::DoFinishRevision()
{
	const TSharedPtr<FBlueprintDiffSnapshot> lSnapshot = m_RevisionRequest.Consume();
	m_CancelRevision.Reset();
	if (!m_WorkingAsset.IsValid())
		return;
	if (!lSnapshot->Error.IsEmpty())
	{
		m_Status = lSnapshot->Error;
		return;
	}

	const FPackagePath lTempPath = FPackagePath::FromLocalPath(lSnapshot->Filename);
	if (!FPackageName::IsTempPackage(lTempPath.GetPackageName()))
	{
		m_Status = LOCTEXT("InvalidSnapshotPath", "The revision could not be opened as a temporary asset package.");
		return;
	}
	UPackage * const lPackage = DiffUtils::LoadPackageForDiff(lTempPath,
		FPackagePath::FromLocalPath(lSnapshot->SourceFilename));
	if (lPackage)
	{
		lPackage->FullyLoad();
		ResetLoaders(lPackage);
	}
	DoApplyRevision(lPackage, lSnapshot->SourceFilename, lSnapshot->Commit, lSnapshot->Revision);
}

void SBlueprintDiffEdit::DoApplyRevision(UPackage * aRevisionPackage, const FString & aOriginalFilename,
	const FBlueprintDiffCommit & aCommit, FRevisionPtr aHistoryRevision)
{
	UObject * const lWorking = m_WorkingAsset.Get();
	UObject * lRevisionAsset = nullptr;
	if (lWorking && aRevisionPackage && aRevisionPackage != lWorking->GetOutermost())
	{
		lRevisionAsset = StaticFindObject(lWorking->GetClass(), aRevisionPackage, *lWorking->GetName(), true);
		if (!lRevisionAsset)
			lRevisionAsset = StaticFindObject(lWorking->GetClass(), aRevisionPackage, *FPaths::GetBaseFilename(aOriginalFilename), true);
	}
	if (!lRevisionAsset)
	{
		m_Status = LOCTEXT("InvalidRevision", "This revision could not be loaded as an asset of the same type.");
		return;
	}

	DoCancelPendingFocus();
	DoSetWorkingGraphEditor(nullptr);
	DoClearSettingComparison();
	DoBuildRevisionGraph(nullptr);
	m_NodeHighlights->Reset();
	m_Revision = MoveTemp(aHistoryRevision);
	m_Commit = aCommit;
	m_RevisionSourcePackage = FPackagePath::FromLocalPath(aOriginalFilename).GetPackageFName();
	m_RevisionAsset.Reset(lRevisionAsset);
	if (UBlueprint * const lBlueprint = Cast<UBlueprint>(lRevisionAsset); lBlueprint && !lBlueprint->SkeletonGeneratedClass)
		FKismetEditorUtilities::GenerateBlueprintSkeleton(lBlueprint);

	m_Status = FText::GetEmpty();
	DoRebuildGraphList();
}

void SBlueprintDiffEdit::DoRebuildGraphList()
{
	if (!m_WorkingAsset.IsValid() || !m_RevisionAsset)
		return;

	const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
	const TSharedPtr<IMaterialEditor> lMaterialEditor = m_MaterialEditor.Pin();
	const UBlueprint * const lWorkingBlueprint = Cast<UBlueprint>(m_WorkingAsset.Get());
	const UBlueprint * const lRevisionBlueprint = Cast<UBlueprint>(m_RevisionAsset.Get());
	const UEdGraph * const lFocusedGraph = lEditor && lEditor->GetCurrentMode() != DESIGNER_MODE
		? lEditor->GetFocusedGraph() : DoGetActiveMaterialGraph();

	FBlueprintGraphDiffs lDiffs(m_RevisionSourcePackage);
	const TGuardValue<FBlueprintGraphDiffs *> lCache(m_CurrentGraphDiffs, &lDiffs);
	TArray<FBlueprintGraphChange> lChangedGraphs;
	FText lSettingsLabel = LOCTEXT("BlueprintSettings", "Blueprint Settings");
	if (lWorkingBlueprint && lRevisionBlueprint)
	{
		lChangedGraphs = BlueprintDiffModel::FindChangedGraphs(lRevisionBlueprint, lWorkingBlueprint, &lDiffs);
		m_Settings = BlueprintDiffModel::FindChangedSettings(lRevisionBlueprint, lWorkingBlueprint, m_RevisionSourcePackage);
	}
	else if (UMaterialInterface * const lWorking = lMaterialEditor ? lMaterialEditor->GetMaterialInterface() : nullptr)
	{
		m_MaterialGraphDiffs.ByGraphPair.Reset();
		UMaterialInterface & lRevision = *CastChecked<UMaterialInterface>(m_RevisionAsset.Get());
		lSettingsLabel = LOCTEXT("MaterialSettings", "Material Settings");
		m_Settings = BlueprintDiffModel::FindChangedProperties(lRevision, *lWorking, lSettingsLabel);
		if (UMaterial * const lMaterial = Cast<UMaterial>(lWorking))
		{
			FBlueprintGraphChange lChange = MaterialDiffModel::FindChangedGraphs(
				*CastChecked<UMaterial>(&lRevision), *lMaterial, m_MaterialGraphDiffs);
			if (lChange.HasRootChanges || !lChange.ChangedChildren.IsEmpty())
				lChangedGraphs.Add(MoveTemp(lChange));
		}
	}
	else
		return;

	TArray<FGraphPtr> lNewList;
	for (FBlueprintGraphChange & lChange : lChangedGraphs)
	{
		const UEdGraph * const lOld = lChange.Root.Revision.Get();
		const UEdGraph * const lNew = lChange.Root.Working.Get();
		FGraphPtr lRow = MakeShared<FBlueprintDiffGraph>();
		if (lMaterialEditor)
			lRow->Label = LOCTEXT("MaterialGraph", "Material Graph");
		else if (!lNew)
			lRow->Label = FText::Format(LOCTEXT("RemovedGraph", "{0} (removed)"), FText::FromName(lOld->GetFName()));
		else if (!lOld)
			lRow->Label = FText::Format(LOCTEXT("AddedGraphRow", "{0} (added)"), FText::FromName(lNew->GetFName()));
		else if (lOld->GetFName() != lNew->GetFName())
			lRow->Label = FText::Format(LOCTEXT("RenamedGraph", "{0} → {1}"),
				FText::FromName(lOld->GetFName()), FText::FromName(lNew->GetFName()));
		else
			lRow->Label = FText::FromName(lNew->GetFName());

		lRow->Root = lChange.Root;
		lRow->HasRootChanges = lChange.HasRootChanges;
		lRow->ChangedChildren = MoveTemp(lChange.ChangedChildren);
		lNewList.Add(MoveTemp(lRow));
	}

	lNewList.Sort([](const FGraphPtr & aLeft, const FGraphPtr & aRight)
	{
		return aLeft->Label.CompareTo(aRight->Label) < 0;
	});

	if (!m_Settings.IsEmpty())
	{
		FGraphPtr lSettings = MakeShared<FBlueprintDiffGraph>();
		lSettings->Section = EBlueprintDiffSection::Settings;
		lSettings->Label = lSettingsLabel;
		lNewList.Insert(MoveTemp(lSettings), 0);
	}

	m_Widgets.Reset();
	const UWidgetBlueprint * const lRevisionWidget = Cast<UWidgetBlueprint>(lRevisionBlueprint);
	const UWidgetBlueprint * const lWorkingWidget = Cast<UWidgetBlueprint>(lWorkingBlueprint);
	if (lRevisionWidget && lWorkingWidget)
	{
		m_Widgets = BlueprintDiffModel::FindChangedWidgets(lRevisionWidget, lWorkingWidget);
		if (!m_Widgets.IsEmpty())
		{
			FGraphPtr lWidgets = MakeShared<FBlueprintDiffGraph>();
			lWidgets->Section = EBlueprintDiffSection::Widgets;
			lWidgets->Label = LOCTEXT("WidgetChanges", "Widgets");
			lNewList.Insert(MoveTemp(lWidgets), 0);
		}
	}

	FGraphPtr lSelection = DoTakeSavedDiffTab(lNewList);
	if (!lSelection)
	{
		for (const FGraphPtr & lRow : lNewList)
		{
			if (m_SelectedGraph && ((lRow->Section != EBlueprintDiffSection::Graph && lRow->Section == m_SelectedGraph->Section)
				|| IsSameRootGraph(lRow->Root, m_SelectedGraph->Root)))
			{
				lSelection = lRow;
				break;
			}
		}
	}
	if (!lSelection && lFocusedGraph)
	{
		for (const FGraphPtr & lRow : lNewList)
		{
			if (FindWorkingGraph(*lRow, lFocusedGraph))
			{
				lSelection = lRow;
				break;
			}
		}
	}

	const bool lShouldOpenFirst = !lSelection && !m_SelectedGraph && m_Graphs.IsEmpty() && !lNewList.IsEmpty();
	if (lShouldOpenFirst)
		lSelection = lNewList[0];

	m_Graphs = MoveTemp(lNewList);
	{
		const TGuardValue<bool> lGuard(m_RebuildingList, true);
		if (lSelection)
			m_GraphList->SetSelection(lSelection, ESelectInfo::Direct);
		else
			m_GraphList->ClearSelection();
		m_GraphList->RequestListRefresh();
	}
	const bool lOpenGraph = lShouldOpenFirst && lSelection->Section == EBlueprintDiffSection::Graph
		&& m_SavedWorkingTab.IsEmpty() && m_SavedDiffTab.IsEmpty();
	DoSelectGraph(lSelection, lOpenGraph ? ESelectInfo::OnMouseClick : ESelectInfo::Direct);
}

void SBlueprintDiffEdit::DoBuildRevisionGraph(UEdGraph * aGraph)
{
	DoSetGraphLock(nullptr);
	m_RevisionGraphEditor.Reset();

	if (!aGraph)
	{
		const FText lText = !m_RevisionAsset.IsValid() ? LOCTEXT("SelectRevisionPlaceholder", "Select a revision to compare.")
			: m_Graphs.IsEmpty() ? LOCTEXT("NoDifferences", "No differences found.")
			: m_SelectedGraph ? LOCTEXT("RevisionGraphMissing", "No graph in the selected revision.")
			: LOCTEXT("SelectDifference", "Select a section with changes.");
		m_RevisionGraphBox->SetContent(SNew(STextBlock)
			.Text(lText)
			.Justification(ETextJustify::Center));
		return;
	}

	SGraphEditor::FGraphEditorEvents lEvents;
	lEvents.OnCreateNodeOrPinMenu = SGraphEditor::FOnCreateNodeOrPinMenu::CreateLambda(
		[](UEdGraph * aGraph, const UEdGraphNode * aNode, const UEdGraphPin * aPin, FMenuBuilder * aMenu, bool aIsDebugging)
		{
			aMenu->AddMenuEntry(FGenericCommands::Get().Copy);
			return FActionMenuContent(aMenu->MakeWidget());
		});

	m_RevisionGraphEditor = SNew(SGraphEditor)
		.GraphToEdit(aGraph)
		.DiffResults(m_NodeHighlights)
		.IsEditable(false)
		.GraphEvents(lEvents)
		.AdditionalCommands(m_RevisionCommands);
	m_RevisionGraphBox->SetContent(m_RevisionGraphEditor.ToSharedRef());
}

void SBlueprintDiffEdit::DoSelectGraph(FGraphPtr aGraph, ESelectInfo::Type aSelectInfo)
{
	if (m_RebuildingList)
		return;

	const bool lSameRootGraph = aGraph && m_SelectedGraph && IsSameRootGraph(aGraph->Root, m_SelectedGraph->Root);
	if (!aGraph || !m_SelectedGraph || aGraph->Section != m_SelectedGraph->Section)
		DoClearSettingComparison();
	m_SelectedGraph = aGraph;
	FBlueprintGraphPair lGraphs;
	if (aGraph && aGraph->Section == EBlueprintDiffSection::Graph)
	{
		lGraphs = aGraph->Root;
		if (aSelectInfo == ESelectInfo::Direct)
		{
			if (lSameRootGraph && aGraph->ChangedChildren.Contains(m_DisplayedGraphs))
				lGraphs = m_DisplayedGraphs;
			const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
			const UEdGraph * const lFocusedGraph = lEditor ? lEditor->GetFocusedGraph() : DoGetActiveMaterialGraph();
			if (const FBlueprintGraphPair * const lFocusedPair = FindWorkingGraph(*aGraph, lFocusedGraph))
				lGraphs = *lFocusedPair;
		}
	}

	FBlueprintGraphDiffs lDiffs(m_RevisionSourcePackage);
	const TGuardValue<FBlueprintGraphDiffs *> lCache(m_CurrentGraphDiffs, m_CurrentGraphDiffs ? m_CurrentGraphDiffs : &lDiffs);
	const bool lChangedPair = lGraphs != m_DisplayedGraphs;
	DoShowGraphPair(lGraphs, aSelectInfo != ESelectInfo::Direct);
	DoRefreshChanges();
	if (aGraph && aGraph->Section == EBlueprintDiffSection::Widgets && aSelectInfo != ESelectInfo::Direct
		&& !m_Changes.IsEmpty())
	{
		DoSelectWorkingWidget(m_Changes[0]->WorkingWidget);
	}
	if (lChangedPair)
		DoFocusFirstChange();
	if (aSelectInfo != ESelectInfo::Direct)
	{
		DoSelectWorkingFunction(aGraph);
		DoRememberDiffTab();
	}
}

void SBlueprintDiffEdit::DoSelectWorkingFunction(FGraphPtr aGraph)
{
	const UEdGraph * const lGraph = aGraph ? aGraph->Root.Working.Get() : nullptr;
	const UBlueprint * const lBlueprint = Cast<UBlueprint>(m_WorkingAsset.Get());
	const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
	if (m_RebuildingList || !lGraph || !lBlueprint || !lEditor || !lBlueprint->FunctionGraphs.Contains(lGraph))
		return;

	if (const TSharedPtr<SMyBlueprint> lMyBlueprint = DoGetWorkingMemberList(lEditor.ToSharedRef()))
		lMyBlueprint->SelectItemByName(lGraph->GetFName(), ESelectInfo::OnMouseClick, NodeSectionID::FUNCTION);
}

void SBlueprintDiffEdit::DoShowGraphPair(const FBlueprintGraphPair & aPair, bool aOpenWorking)
{
	const bool lChangedPair = aPair != m_DisplayedGraphs;
	if (lChangedPair)
		DoCancelPendingFocus();
	m_DisplayedGraphs = aPair;
	UEdGraph * const lOldGraph = aPair.Revision.Get();
	UEdGraph * const lWorkingGraph = aPair.Working.Get();
	const bool lShowingSettings = m_SelectedGraph
		&& m_SelectedGraph->Section != EBlueprintDiffSection::Graph && m_SettingComparison.IsValid();
	if (!lShowingSettings && (!lOldGraph || !m_RevisionGraphEditor || m_RevisionGraphEditor->GetCurrentGraph() != lOldGraph))
	{
		m_NodeHighlights->Reset();
		DoBuildRevisionGraph(lOldGraph);
	}

	if (m_WatchedWorkingGraph.Get() != lWorkingGraph)
	{
		if (UEdGraph * const lPrevious = m_WatchedWorkingGraph.Get())
			lPrevious->RemoveOnGraphChangedHandler(m_GraphChangedHandle);
		m_WatchedWorkingGraph = lWorkingGraph;
		if (lWorkingGraph)
			m_GraphChangedHandle = lWorkingGraph->AddOnGraphChangedHandler(
				FOnGraphChanged::FDelegate::CreateSP(this, &SBlueprintDiffEdit::DoOnGraphChanged));
	}

	TSharedPtr<SGraphEditor> lWorkingEditor;
	if (lWorkingGraph)
	{
		if (const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin())
		{
			UEdGraph * const lFocused = lEditor->GetFocusedGraph();
			if (aOpenWorking || lFocused == lWorkingGraph)
			{
				lWorkingEditor = m_WorkingGraphEditor.Pin();
				if (!lWorkingEditor || lWorkingEditor->GetCurrentGraph() != lWorkingGraph || lFocused != lWorkingGraph)
				{
					lWorkingEditor = lEditor->OpenGraphAndBringToFront(lWorkingGraph, false);
					DoRememberWorkingTab(*lEditor);
				}
			}
		}
		else if (const TSharedPtr<IMaterialEditor> lMaterialEditor = m_MaterialEditor.Pin())
		{
			if (aOpenWorking && DoGetActiveMaterialGraph() != lWorkingGraph)
				lMaterialEditor->JumpToHyperlink(lWorkingGraph);
			lWorkingEditor = SGraphEditor::FindGraphEditorForGraph(lWorkingGraph);
		}
	}
	const bool lChangedEditor = m_WorkingGraphEditor.Pin() != lWorkingEditor;
	DoSetWorkingGraphEditor(lWorkingEditor);
	DoSetGraphLock(lWorkingEditor);
	if ((lChangedPair || lChangedEditor) && !m_CurrentGraphDiffs)
		DoRefreshGraphHighlights();
}

void SBlueprintDiffEdit::DoSetGraphLock(const TSharedPtr<SGraphEditor> & aWorking)
{
	const TSharedPtr<SGraphEditor> lPrevious = m_LockedWorkingEditor.Pin();
	if (lPrevious == aWorking)
		return;

	if (lPrevious && m_RevisionGraphEditor)
	{
		m_RevisionGraphEditor->UnlockFromGraphEditor(lPrevious);
		lPrevious->UnlockFromGraphEditor(m_RevisionGraphEditor);
	}

	m_LockedWorkingEditor.Reset();
	if (aWorking && m_RevisionGraphEditor)
	{
		FVector2f lPosition = FVector2f::ZeroVector;
		float lZoom = 1.0f;
		aWorking->GetViewLocation(lPosition, lZoom);
		m_RevisionGraphEditor->SetViewLocation(lPosition, lZoom);
		m_RevisionGraphEditor->LockToGraphEditor(aWorking);
		aWorking->LockToGraphEditor(m_RevisionGraphEditor);
		m_LockedWorkingEditor = aWorking;
	}
}

void SBlueprintDiffEdit::DoSetWorkingGraphEditor(const TSharedPtr<SGraphEditor> & aWorking)
{
	const TSharedPtr<SGraphEditor> lPrevious = m_WorkingGraphEditor.Pin();
	if (lPrevious == aWorking)
		return;

	if (SGraphPanel * const lPanel = lPrevious ? lPrevious->GetGraphPanel() : nullptr)
	{
		TSharedPtr<TArray<FDiffSingleResult>> & lResults = BlueprintDiffGraphPanel::GetResults(*lPanel);
		if (lResults == m_NodeHighlights)
		{
			lResults.Reset();
			lPanel->Invalidate(EInvalidateWidgetReason::Paint);
		}
	}
	m_WorkingGraphEditor = aWorking;
}

const TArray<FBlueprintNodeDifference> & SBlueprintDiffEdit::DoGetGraphDifferences(const FBlueprintGraphPair & aPair)
{
	if (const auto * const lMaterial = m_MaterialGraphDiffs.ByGraphPair.Find(aPair))
		return *lMaterial;

	check(m_CurrentGraphDiffs);
	return BlueprintDiffModel::GetGraphDifferences(aPair, *m_CurrentGraphDiffs);
}

UEdGraph * SBlueprintDiffEdit::DoGetActiveMaterialGraph() const
{
	const TSharedPtr<IMaterialEditor> lEditor = m_MaterialEditor.Pin();
	const UMaterialInterface * const lMaterial = lEditor ? lEditor->GetMaterialInterface() : nullptr;
	if (!lMaterial)
		return nullptr;

	const TSharedPtr<SDockTab> lTab = FGlobalTabmanager::Get()->GetActiveTab();
	if (!lTab || lTab->GetContent()->GetType() != FName(TEXT("SGraphEditor")))
		return nullptr;

	UEdGraph * const lGraph = StaticCastSharedRef<SGraphEditor>(lTab->GetContent())->GetCurrentGraph();
	return lGraph && lGraph->IsIn(lMaterial) ? lGraph : nullptr;
}

void SBlueprintDiffEdit::DoRefreshGraphHighlights()
{
	m_NodeHighlights->Reset();
	UEdGraph * const lOldGraph = m_DisplayedGraphs.Revision.Get();
	UEdGraph * const lWorkingGraph = m_DisplayedGraphs.Working.Get();
	if (lWorkingGraph)
	{
		if (lOldGraph)
		{
			FBlueprintGraphDiffs lDiffs(m_RevisionSourcePackage);
			const TGuardValue<FBlueprintGraphDiffs *> lCache(m_CurrentGraphDiffs, m_CurrentGraphDiffs ? m_CurrentGraphDiffs : &lDiffs);
			const auto & lResults = DoGetGraphDifferences(m_DisplayedGraphs);
			for (const FBlueprintNodeDifference & lDifference : lResults)
			{
				UEdGraphNode * const lWorkingNode = lDifference.WorkingNode.Get();
				UEdGraphNode * const lOldNode = lDifference.RevisionNode.Get();
				if (!lWorkingNode && !lOldNode)
					continue;

				FDiffSingleResult & lOutline = m_NodeHighlights->Add_GetRef(lDifference.Display);
				lOutline.Node1 = lWorkingNode ? lWorkingNode : lOldNode;
				lOutline.Node2 = lWorkingNode ? lOldNode : nullptr;
			}
		}
		else
		{
			FGraphDiffControl::FNodeDiffContext lContext;
			lContext.NodeTypeDisplayName = LOCTEXT("AddedGraphNodeType", "Node");
			for (UEdGraphNode * const lNode : lWorkingGraph->Nodes)
			{
				if (!lNode || !lNode->NodeGuid.IsValid())
					continue;
				FGraphDiffControl::FNodeMatch lMatch;
				lMatch.NewNode = lNode;
				lMatch.Diff(lContext, m_NodeHighlights.Get());
			}
		}
	}

	if (SGraphPanel * const lPanel = m_RevisionGraphEditor ? m_RevisionGraphEditor->GetGraphPanel() : nullptr)
		lPanel->Invalidate(EInvalidateWidgetReason::Paint);

	const TSharedPtr<SGraphEditor> lEditor = m_WorkingGraphEditor.Pin();
	if (SGraphPanel * const lPanel = lEditor ? lEditor->GetGraphPanel() : nullptr)
	{
		TSharedPtr<TArray<FDiffSingleResult>> & lResults = BlueprintDiffGraphPanel::GetResults(*lPanel);
		if (!lResults || lResults == m_NodeHighlights)
		{
			lResults = m_NodeHighlights->IsEmpty() ? nullptr : m_NodeHighlights;
			lPanel->Invalidate(EInvalidateWidgetReason::Paint);
		}
	}
}

void SBlueprintDiffEdit::DoRefreshChanges()
{
	const FSlateColor lRemovalColor = FAppStyle::Get().GetSlateColor("SourceControl.Diff.SubtractionColor");
	FChangePtr lPrevious;
	if (m_SelectedGraph && m_SelectedGraph->Section != EBlueprintDiffSection::Graph)
	{
		const TArray<FChangePtr> lSelected = m_ChangeList->GetSelectedItems();
		if (!lSelected.IsEmpty())
			lPrevious = lSelected[0];
	}
	m_Changes.Reset();
	if (m_SelectedGraph && m_SelectedGraph->Section == EBlueprintDiffSection::Settings)
	{
		for (const FBlueprintSettingChange & lChange : m_Settings)
		{
			m_Changes.Add(MakeShared<FBlueprintDiffChange>(FBlueprintDiffChange{
				{}, {}, lChange.Label, lChange.IsRemoval ? lRemovalColor : FSlateColor::UseForeground(), {},
				lChange.RevisionValue, lChange.WorkingValue,
				NAME_None, lChange.Target }));
		}
	}
	else if (m_SelectedGraph && m_SelectedGraph->Section == EBlueprintDiffSection::Widgets)
	{
		for (const FBlueprintWidgetChange & lChange : m_Widgets)
		{
			m_Changes.Add(MakeShared<FBlueprintDiffChange>(FBlueprintDiffChange{
				{}, {}, lChange.Values.Label, lChange.Values.IsRemoval ? lRemovalColor : FSlateColor::UseForeground(),
				{}, lChange.Values.RevisionValue,
				lChange.Values.WorkingValue, lChange.WorkingWidget }));
		}
	}
	else if (m_SelectedGraph)
	{
		enum EChangeGroup { Removed, Added, LinkMoved, Other, NodeMoved, GroupCount };
		TArray<FChangePtr> lGroups[GroupCount];
		const auto lGroupForDiff = [](const FDiffSingleResult & aDiff)
		{
			if (aDiff.Diff == EDiffType::NODE_MOVED)
				return NodeMoved;
			if (aDiff.Diff == EDiffType::PIN_LINKEDTO_NODE || aDiff.Diff == EDiffType::PIN_LINKEDTO_PIN)
				return LinkMoved;
			if (aDiff.Category == EDiffType::SUBTRACTION)
				return Removed;
			if (aDiff.Category == EDiffType::ADDITION)
				return Added;
			return Other;
		};

		TArray<FBlueprintGraphPair> lChangedGraphs = m_SelectedGraph->ChangedChildren;
		if (m_SelectedGraph->HasRootChanges)
			lChangedGraphs.Insert(m_SelectedGraph->Root, 0);

		for (const FBlueprintGraphPair & lPair : lChangedGraphs)
		{
			UEdGraph * const lOldGraph = lPair.Revision.Get();
			UEdGraph * const lWorkingGraph = lPair.Working.Get();
			const UEdGraph * const lNamedGraph = lWorkingGraph ? lWorkingGraph : lOldGraph;
			const bool lIsNested = lPair != m_SelectedGraph->Root;
			if (lOldGraph && lWorkingGraph)
			{
				const auto & lResults = DoGetGraphDifferences(lPair);
				for (const FBlueprintNodeDifference & lDifference : lResults)
				{
					const FDiffSingleResult & lResult = lDifference.Display;
					const FText lLabel = lIsNested ? FText::Format(LOCTEXT("NestedChange", "{0} · {1}"),
						FText::FromName(lNamedGraph->GetFName()), lResult.DisplayString) : lResult.DisplayString;
					lGroups[lGroupForDiff(lResult)].Add(MakeShared<FBlueprintDiffChange>(FBlueprintDiffChange{
						GetNodeGuid(lOldGraph, lDifference.RevisionNode.Get()), GetNodeGuid(lWorkingGraph, lDifference.WorkingNode.Get()),
						lLabel, lResult.GetDisplayColor(), lPair, {}, {}, NAME_None, {}, lDifference.LocalVariable, lDifference.Revert,
						lResult.ToolTip }));
				}
			}

			if (!lOldGraph || !lWorkingGraph || (m_Editor.IsValid() && lOldGraph->GetFName() != lWorkingGraph->GetFName()))
			{
				const FText lName = FText::FromName(lNamedGraph->GetFName());
				FText lLabel;
				if (!lOldGraph)
					lLabel = FText::Format(LOCTEXT("GraphAdded", "{0} added"), lName);
				else if (!lWorkingGraph)
					lLabel = FText::Format(LOCTEXT("GraphRemoved", "{0} removed"), lName);
				else
				{
					const FText lFormat = BlueprintDiffFunction::IsFunction(Cast<UBlueprint>(m_WorkingAsset.Get()), lWorkingGraph)
						? LOCTEXT("FunctionRenamed", "Rename function: {0} -> {1}")
						: LOCTEXT("GraphRenamed", "{0} renamed to {1}");
					lLabel = FText::Format(lFormat, FText::FromName(lOldGraph->GetFName()), lName);
				}
				FGuid lNode;
				if (!lOldGraph || !lWorkingGraph)
				{
					for (const UEdGraphNode * const lGraphNode : lNamedGraph->Nodes)
					{
						if (lGraphNode && lGraphNode->NodeGuid.IsValid())
						{
							lNode = lGraphNode->NodeGuid;
							break;
						}
					}
				}
				const EChangeGroup lGroup = !lWorkingGraph ? Removed : !lOldGraph ? Added : Other;
				lGroups[lGroup].Add(MakeShared<FBlueprintDiffChange>(FBlueprintDiffChange{
					lOldGraph ? lNode : FGuid(), lWorkingGraph ? lNode : FGuid(), lLabel,
					lWorkingGraph ? FSlateColor::UseForeground() : lRemovalColor, lPair }));
			}
		}

		for (auto & lGroup : lGroups)
			m_Changes.Append(MoveTemp(lGroup));
	}

	m_ChangeList->ClearSelection();
	m_ChangeList->RequestListRefresh();
	if (m_SelectedGraph && m_SelectedGraph->Section != EBlueprintDiffSection::Graph && !m_Changes.IsEmpty())
	{
		const FChangePtr * const lSelected = m_Changes.FindByPredicate([&lPrevious](const FChangePtr & aChange)
		{
			return lPrevious && (aChange->Setting.Kind != EBlueprintSettingKind::None
				? aChange->Setting == lPrevious->Setting : aChange->Label.EqualTo(lPrevious->Label));
		});
		m_ChangeList->SetSelection(lSelected ? *lSelected : m_Changes[0], ESelectInfo::Direct);
	}

	DoRefreshGraphHighlights();
}

void SBlueprintDiffEdit::DoFocusChange(FChangePtr aChange, ESelectInfo::Type aSelectInfo)
{
	if (!aChange || !m_SelectedGraph)
		return;

	if (m_SelectedGraph->Section != EBlueprintDiffSection::Graph)
		DoShowSettingChange(aChange);
	else
	{
		if (aChange->Graphs != m_DisplayedGraphs || (aChange->Graphs.Working.IsValid() && !m_WorkingGraphEditor.IsValid()))
			DoShowGraphPair(aChange->Graphs, true);
		DoCancelPendingFocus();
		if (aChange->RevisionNode.IsValid() || aChange->WorkingNode.IsValid())
		{
			m_PendingFocus = aChange;
			m_FocusDeadline = FPlatformTime::Seconds() + 2.0;
			m_FocusHandle = FSlateApplication::Get().OnPostTick().AddSP(this, &SBlueprintDiffEdit::DoApplyPendingFocus);
		}
	}

	if (aSelectInfo == ESelectInfo::OnNavigation || aSelectInfo == ESelectInfo::OnKeyPress)
		DoSelectChangeMember(aChange);
}

void SBlueprintDiffEdit::DoSelectChangeMember(FChangePtr aChange)
{
	if (!aChange || !m_SelectedGraph)
		return;
	if (m_SelectedGraph->Section == EBlueprintDiffSection::Widgets)
	{
		DoSelectWorkingWidget(aChange->WorkingWidget);
		return;
	}
	if (m_SelectedGraph->Section == EBlueprintDiffSection::Settings)
	{
		DoSelectSettingMember(aChange);
		return;
	}

	const UEdGraph * const lGraph = aChange->Graphs.Working.Get();
	if (m_MaterialEditor.IsValid())
	{
		if (const auto lGraphEditor = m_WorkingGraphEditor.Pin())
		{
			lGraphEditor->ClearSelectionSet();
			if (UEdGraphNode * const lNode = FindNode(lGraph, aChange->WorkingNode))
				lGraphEditor->SetNodeSelection(lNode, true);
		}
		return;
	}

	const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
	if (!aChange->LocalVariable.Variable.IsValid() || aChange->LocalVariable.Category == EDiffType::SUBTRACTION
		|| !lGraph || !lEditor)
		return;

	const auto * const lEntry = Cast<UK2Node_FunctionEntry>(FBlueprintEditorUtils::GetEntryNode(lGraph));
	const FBPVariableDescription * const lVariable = lEntry ? lEntry->LocalVariables.FindByPredicate(
		[&](const FBPVariableDescription & aVariable) { return aVariable.VarGuid == aChange->LocalVariable.Variable; }) : nullptr;
	if (!lVariable)
		return;

	const FName lName = lVariable->VarName;
	if (const TSharedPtr<SMyBlueprint> lMyBlueprint = DoGetWorkingMemberList(lEditor.ToSharedRef()))
	{
		if (lEditor->GetFocusedGraph() != lGraph)
			DoShowGraphPair(aChange->Graphs, true);
		if (lEditor->GetFocusedGraph() == lGraph)
			lMyBlueprint->SelectItemByName(lName, ESelectInfo::OnMouseClick, NodeSectionID::LOCAL_VARIABLE);
	}
}

void SBlueprintDiffEdit::DoSelectSettingMember(FChangePtr aChange)
{
	if (!aChange || aChange->Setting.Member.IsNone())
		return;
	const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
	const UBlueprint * const lBlueprint = Cast<UBlueprint>(m_WorkingAsset.Get());
	if (!lEditor || !lBlueprint)
		return;

	const FBlueprintSettingTarget & lTarget = aChange->Setting;
	const UObject * const lDefaults = DiffUtils::GetCDO(lBlueprint);
	const FProperty * const lProperty = lDefaults ? FindFProperty<FProperty>(lDefaults->GetClass(), lTarget.Member) : nullptr;
	if (FBlueprintEditorUtils::FindNewVariableIndex(lBlueprint, lTarget.Member) == INDEX_NONE
		&& !(lTarget.Kind == EBlueprintSettingKind::ClassDefault && lProperty))
		return;

	if (const TSharedPtr<SMyBlueprint> lMyBlueprint = DoGetWorkingMemberList(lEditor.ToSharedRef()))
	{
		const bool lDispatcher = lTarget.IsDispatcher || (lProperty && lProperty->IsA<FMulticastDelegateProperty>());
		lMyBlueprint->SelectItemByName(lTarget.Member, ESelectInfo::OnMouseClick,
			lDispatcher ? NodeSectionID::DELEGATE : NodeSectionID::VARIABLE);
	}
}

TSharedPtr<SMyBlueprint> SBlueprintDiffEdit::DoGetWorkingMemberList(const TSharedRef<IBlueprintEditor> & aEditor)
{
	FBlueprintEditor & lNative = static_cast<FBlueprintEditor &>(*aEditor);
	if (lNative.GetToolkitFName() == TEXT("WidgetBlueprintEditor") && lNative.GetCurrentMode() == DESIGNER_MODE)
	{
		lNative.SetCurrentMode(GRAPH_MODE);
		DoRememberWorkingTab(*aEditor);
	}
	const TSharedPtr<FTabManager> lTabs = lNative.GetTabManager();
	if (!lTabs->FindExistingLiveTab(FBlueprintEditorTabs::MyBlueprintID))
		lTabs->TryInvokeTab(FBlueprintEditorTabs::MyBlueprintID);
	if (!lTabs->FindExistingLiveTab(FBlueprintEditorTabs::DetailsID))
		lTabs->TryInvokeTab(FBlueprintEditorTabs::DetailsID);
	return lNative.GetMyBlueprintWidget();
}

void SBlueprintDiffEdit::DoShowSettingChange(const FChangePtr & aChange)
{
	const FBlueprintSettingTarget & lTarget = aChange->Setting;
	const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
	UBlueprint * const lBlueprint = Cast<UBlueprint>(m_WorkingAsset.Get());
	UObject * lObject = nullptr;
	FName lPropertyName;
	if (lBlueprint && lEditor)
	{
		if (lTarget.Kind == EBlueprintSettingKind::ClassSetting)
		{
			lObject = lBlueprint;
			lPropertyName = lTarget.Property;
		}
		else if (lTarget.Kind == EBlueprintSettingKind::ClassDefault || (lTarget.Kind == EBlueprintSettingKind::Member && !lTarget.IsDispatcher))
		{
			lObject = const_cast<UObject *>(DiffUtils::GetCDO(lBlueprint));
			lPropertyName = lTarget.Member;
		}
	}
	const bool lSameSetting = m_ActiveSetting && lTarget.Kind != EBlueprintSettingKind::None
		&& lTarget == m_ActiveSetting->Setting && m_SettingObject.Get() == lObject;
	m_ActiveSetting = aChange;
	const bool lWidgetChange = m_SelectedGraph->Section == EBlueprintDiffSection::Widgets;
	if (m_SettingComparison && (lSameSetting || lWidgetChange))
		return;

	m_SettingObject = lObject;
	m_SingleSettingEditor.Reset();
	if (lTarget.Kind == EBlueprintSettingKind::MemberMetadata || (lTarget.Kind == EBlueprintSettingKind::MemberProperty
		&& lTarget.Property == GET_MEMBER_NAME_CHECKED(FBPVariableDescription, Category)))
	{
		m_SettingComparison = SNew(SBox).Padding(8.0f).VAlign(VAlign_Top)
		[
			SNew(STextBlock).Text_Lambda([this] { return m_ActiveSetting ? m_ActiveSetting->Label : FText(); }).AutoWrapText(true)
		];
		m_RevisionGraphBox->SetContent(m_SettingComparison.ToSharedRef());
		return;
	}

	TSharedPtr<SWidget> lValueEditor;
	const FProperty * const lProperty = lObject ? FindFProperty<FProperty>(lObject->GetClass(), lPropertyName) : nullptr;
	if (lProperty && lProperty->HasAnyPropertyFlags(CPF_Edit) && !lProperty->HasAnyPropertyFlags(CPF_EditConst | CPF_DisableEditOnTemplate)
		&& !lProperty->IsA<FMulticastDelegateProperty>() && !lProperty->IsA<FDelegateProperty>())
	{
		FPropertyEditorModule & lModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
		FBlueprintEditor & lNative = static_cast<FBlueprintEditor &>(*lEditor);
		FSinglePropertyParams lParams;
		lParams.NamePlacement = EPropertyNamePlacement::Hidden;
		lParams.NotifyHook = &lNative;
		lParams.bHideResetToDefault = true;
		m_SingleSettingEditor = lModule.CreateSingleProperty(lObject, lPropertyName, lParams);
		if (m_SingleSettingEditor && m_SingleSettingEditor->HasValidProperty())
			lValueEditor = m_SingleSettingEditor;
		else
		{
			FDetailsViewArgs lArgs;
			lArgs.bAllowSearch = false;
			lArgs.bShowOptions = false;
			lArgs.bShowObjectLabel = false;
			lArgs.bHideSelectionTip = true;
			lArgs.NameAreaSettings = FDetailsViewArgs::HideNameArea;
			lArgs.NotifyHook = &lNative;
			const TSharedRef<IDetailsView> lDetails = lModule.CreateDetailView(lArgs);
			lDetails->SetIsPropertyVisibleDelegate(FIsPropertyVisible::CreateLambda([lPropertyName](const FPropertyAndParent & aProperty)
			{
				const FProperty * const lRoot = aProperty.ParentProperties.IsEmpty() ? &aProperty.Property : aProperty.ParentProperties.Last();
				return lRoot->GetFName() == lPropertyName;
			}));
			lDetails->SetObject(lObject);
			lValueEditor = lDetails;
		}
	}
	const TSharedRef<SWidget> lValues = SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(8.0f)
		[
			SNew(STextBlock).Text_Lambda([this] { return m_ActiveSetting ? m_ActiveSetting->Label : FText(); }).AutoWrapText(true)
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(8.0f)
		[
			SNew(SBox).MaxDesiredHeight(110.0f)
			[
				SNew(SScrollBox)
				+ SScrollBox::Slot()
				[
					SNew(STextBlock).Text_Lambda([this]
					{
						return m_ActiveSetting ? FText::Format(LOCTEXT("RevisionSetting", "Revision\n{0}"), m_ActiveSetting->RevisionValue) : FText();
					}).AutoWrapText(true)
				]
			]
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(8.0f, 4.0f)
		[
			SNew(STextBlock).Text(LOCTEXT("WorkingSettingLabel", "Working"))
		]
		+ SVerticalBox::Slot().FillHeight(1.0f).Padding(8.0f, 0.0f)
		[
			lValueEditor ? StaticCastSharedRef<SWidget>(SNew(SBox).VAlign(VAlign_Top)
				.IsEnabled(this, &SBlueprintDiffEdit::CanEditBlueprint)[lValueEditor.ToSharedRef()])
				: StaticCastSharedRef<SWidget>(SNew(SScrollBox) + SScrollBox::Slot()
				[
					SNew(STextBlock).Text_Lambda([this] { return m_ActiveSetting ? m_ActiveSetting->WorkingValue : FText(); }).AutoWrapText(true)
				])
		];
	if (lWidgetChange)
	{
		m_SettingComparison = SNew(SSplitter)
			.Orientation(Orient_Vertical)
			+ SSplitter::Slot().Value(0.72f).MinSize(96.0f)
			[
				DoBuildRevisionWidgetPreview()
			]
			+ SSplitter::Slot().Value(0.28f).MinSize(96.0f)
			[
				lValues
			];
	}
	else
		m_SettingComparison = lValues;
	m_RevisionGraphBox->SetContent(m_SettingComparison.ToSharedRef());
}

void SBlueprintDiffEdit::DoClearSettingComparison()
{
	if (m_SettingComparison)
		m_RevisionGraphBox->SetContent(SNullWidget::NullWidget);
	m_SettingComparison.Reset();
	m_SingleSettingEditor.Reset();
	m_SettingObject.Reset();
	m_ActiveSetting.Reset();
	if (m_RevisionWidgetInstance)
	{
		UUserWidget * const lInstance = m_RevisionWidgetInstance.Get();
		m_RevisionWidgetInstance.Reset();
		FWidgetBlueprintEditorUtils::DestroyUserWidget(lInstance);
	}
}

TSharedRef<SWidget> SBlueprintDiffEdit::DoBuildRevisionWidgetPreview()
{
	UWidgetBlueprint * const lRevision = Cast<UWidgetBlueprint>(m_RevisionAsset.Get());
	const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
	if (!lRevision || !lRevision->WidgetTree || !lRevision->GeneratedClass
		|| !lRevision->GeneratedClass->IsChildOf<UUserWidget>()
		|| !lEditor || lEditor->GetToolkitFName() != TEXT("WidgetBlueprintEditor"))
	{
		return SNew(STextBlock).Text(LOCTEXT("NoRevisionLayout", "No widget layout is available for this revision."));
	}

	FWidgetBlueprintEditor & lWidgetEditor = static_cast<FWidgetBlueprintEditor &>(*lEditor);
	m_RevisionWidgetInstance.Reset(FWidgetBlueprintEditorUtils::CreateUserWidgetFromBlueprint(
		lWidgetEditor.GetPreviewScene()->GetWorld(), lRevision, { EWidgetDesignFlags::Designing }));
	if (!m_RevisionWidgetInstance->GetRootWidget())
		return SNew(STextBlock).Text(LOCTEXT("NoRevisionLayout", "No widget layout is available for this revision."));

	const FUintVector2 lDefaultResolution = GetDefault<UWidgetDesignerSettings>()->DefaultPreviewResolution;
	int32 lWidth = lDefaultResolution.X;
	int32 lHeight = lDefaultResolution.Y;
	bool lCommonResolutionSelected = false;
	if (GConfig->GetBool(TEXT("UMGEditor.Designer"), TEXT("bCommonResolutionSelected"), lCommonResolutionSelected, GEditorPerProjectIni)
		&& lCommonResolutionSelected)
	{
		GConfig->GetInt(TEXT("UMGEditor.Designer"), TEXT("PreviewWidth"), lWidth, GEditorPerProjectIni);
		GConfig->GetInt(TEXT("UMGEditor.Designer"), TEXT("PreviewHeight"), lHeight, GEditorPerProjectIni);
	}

	const TSharedRef<SWidget> lWidget = m_RevisionWidgetInstance->TakeWidget();
	lWidget->SlatePrepass(1.0f);
	const FVector2D lResolution(FMath::Max(1, lWidth), FMath::Max(1, lHeight));
	const auto [lArea, lSize] = FWidgetBlueprintEditorUtils::GetWidgetPreviewAreaAndSize(
		m_RevisionWidgetInstance.Get(), lWidget->GetDesiredSize(), lResolution, m_RevisionWidgetInstance->DesignSizeMode, {});
	const float lDPIScale = FWidgetBlueprintEditorUtils::GetWidgetPreviewDPIScale(m_RevisionWidgetInstance.Get(), lResolution);

	return SNew(SScaleBox)
		.Stretch(EStretch::ScaleToFit)
		.Visibility(EVisibility::HitTestInvisible)
		[
			SNew(SBox)
			.WidthOverride(lArea.X)
			.HeightOverride(lArea.Y)
			.HAlign(HAlign_Left)
			.VAlign(VAlign_Top)
			.Clipping(EWidgetClipping::ClipToBounds)
			[
				SNew(SDPIScaler)
				.DPIScale(lDPIScale)
				[
					SNew(SBox)
					.WidthOverride(lSize.X / lDPIScale)
					.HeightOverride(lSize.Y / lDPIScale)
					[
						lWidget
					]
				]
			]
		];
}

void SBlueprintDiffEdit::DoSelectWorkingWidget(FName aWidget)
{
	const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
	UWidgetBlueprint * const lBlueprint = Cast<UWidgetBlueprint>(Cast<UBlueprint>(m_WorkingAsset.Get()));
	if (!lEditor || !lBlueprint || lEditor->GetToolkitFName() != TEXT("WidgetBlueprintEditor"))
		return;

	FWidgetBlueprintEditor & lWidgetEditor = static_cast<FWidgetBlueprintEditor &>(*lEditor);
	lWidgetEditor.SetCurrentMode(DESIGNER_MODE);
	if (UWidget * const lWidget = lBlueprint->WidgetTree ? lBlueprint->WidgetTree->FindWidget(aWidget) : nullptr)
		lWidgetEditor.SelectWidgets({ lWidgetEditor.GetReferenceFromTemplate(lWidget) }, false);
	else
		lWidgetEditor.SelectWidgets({}, false);
}

void SBlueprintDiffEdit::DoFocusFirstChange()
{
	// Automatic focus must not replace a different working editor tab.
	if (m_DisplayedGraphs.Working.IsValid() && !m_WorkingGraphEditor.IsValid())
		return;

	const FChangePtr * const lFirst = m_Changes.FindByPredicate([this](const FChangePtr & aChange)
	{
		return aChange->Graphs == m_DisplayedGraphs && (aChange->RevisionNode.IsValid() || aChange->WorkingNode.IsValid());
	});
	if (lFirst && !m_ChangeList->IsItemSelected(*lFirst))
		m_ChangeList->SetSelection(*lFirst, ESelectInfo::Direct);
}

void SBlueprintDiffEdit::DoApplyPendingFocus(float aDeltaTime)
{
	if (!m_PendingFocus || m_PendingFocus->Graphs != m_DisplayedGraphs || FPlatformTime::Seconds() >= m_FocusDeadline)
	{
		DoCancelPendingFocus();
		return;
	}

	const TSharedPtr<SGraphEditor> lWorkingEditor = m_WorkingGraphEditor.Pin();
	SGraphPanel * const lRevisionPanel = m_RevisionGraphEditor ? m_RevisionGraphEditor->GetGraphPanel() : nullptr;
	SGraphPanel * const lWorkingPanel = lWorkingEditor ? lWorkingEditor->GetGraphPanel() : nullptr;
	if ((lRevisionPanel && !IsReadyForDiffFocus(*lRevisionPanel)) || (lWorkingPanel && !IsReadyForDiffFocus(*lWorkingPanel)))
	{
		m_FocusPanelsReady = false;
		return;
	}

	UEdGraphNode * const lOldNode = FindNode(m_DisplayedGraphs.Revision.Get(), m_PendingFocus->RevisionNode);
	UEdGraphNode * const lWorkingNode = FindNode(m_DisplayedGraphs.Working.Get(), m_PendingFocus->WorkingNode);
	FVector2f lOldAnchor, lWorkingAnchor;
	if ((lOldNode && lRevisionPanel && !GetDiffFocusAnchor(lRevisionPanel, lOldNode, lOldAnchor))
		|| (lWorkingNode && lWorkingPanel && !GetDiffFocusAnchor(lWorkingPanel, lWorkingNode, lWorkingAnchor)))
	{
		m_FocusPanelsReady = false;
		return;
	}

	const bool lHasOldAnchor = lOldNode && lRevisionPanel;
	const bool lHasWorkingAnchor = lWorkingNode && lWorkingPanel;
	if (!lHasOldAnchor && !lHasWorkingAnchor)
	{
		DoCancelPendingFocus();
		return;
	}

	// Give the graph editors' deferred view lock a paint pass after both panes finish laying out.
	if (!m_FocusPanelsReady)
	{
		m_FocusPanelsReady = true;
		return;
	}

	const float lZoom = lWorkingPanel ? lWorkingPanel->GetZoomAmount() : lRevisionPanel->GetZoomAmount();
	if (lRevisionPanel)
		FocusDiffPanel(*lRevisionPanel, lHasOldAnchor ? lOldAnchor : lWorkingAnchor, lZoom);
	if (lWorkingPanel)
		FocusDiffPanel(*lWorkingPanel, lHasWorkingAnchor ? lWorkingAnchor : lOldAnchor, lZoom);
	DoCancelPendingFocus();
}

void SBlueprintDiffEdit::DoCancelPendingFocus()
{
	if (m_FocusHandle.IsValid())
	{
		if (FSlateApplication::IsInitialized())
			FSlateApplication::Get().OnPostTick().Remove(m_FocusHandle);
		m_FocusHandle.Reset();
	}
	m_PendingFocus.Reset();
	m_FocusPanelsReady = false;
}

void SBlueprintDiffEdit::DoSavePaneSize(EPaneSplit aSplit)
{
	SSplitter & lSplitter = *m_Splitters[aSplit];
	const float lFirst = lSplitter.SlotAt(0).GetSizeValue();
	const float lTotal = lFirst + lSplitter.SlotAt(1).GetSizeValue();
	if (lFirst <= 0.0f || lTotal <= lFirst)
		return;

	const float lFraction = lFirst / lTotal;
	if (!FMath::IsNearlyEqual(lFraction, GetSavedPaneSize(aSplit)))
	{
		GConfig->SetFloat(LAYOUT_SECTION, PANE_SIZE_KEYS[aSplit], lFraction, GEditorPerProjectIni);
		GConfig->Flush(false, GEditorPerProjectIni);
		OnPaneSizeChanged.Broadcast(aSplit, lFraction);
	}
}

void SBlueprintDiffEdit::DoApplyPaneSize(int32 aSplit, float aFraction)
{
	SSplitter & lSplitter = *m_Splitters[aSplit];
	lSplitter.SlotAt(0).SetSizeValue(aFraction);
	lSplitter.SlotAt(1).SetSizeValue(1.0f - aFraction);
	lSplitter.Invalidate(EInvalidateWidgetReason::Layout);
}

TSharedRef<ITableRow> SBlueprintDiffEdit::DoBuildGraphRow(FGraphPtr aGraph, const TSharedRef<STableViewBase> & aOwner)
{
	const FSlateColor lColor = aGraph->Section == EBlueprintDiffSection::Graph && !aGraph->Root.Working.IsValid()
		? FAppStyle::Get().GetSlateColor("SourceControl.Diff.SubtractionColor") : FSlateColor::UseForeground();
	return SNew(STableRow<FGraphPtr>, aOwner)
	[
		SNew(STextBlock).Text(aGraph->Label).ToolTipText(aGraph->Label).ColorAndOpacity(lColor)
	];
}

TSharedRef<ITableRow> SBlueprintDiffEdit::DoBuildChangeRow(FChangePtr aChange, const TSharedRef<STableViewBase> & aOwner)
{
	return SNew(STableRow<FChangePtr>, aOwner)
	[
		SNew(STextBlock).Text(aChange->Label).ToolTipText(aChange->Tooltip.IsEmpty() ? aChange->Label : aChange->Tooltip)
		.ColorAndOpacity(aChange->Color)
	];
}

bool SBlueprintDiffEdit::CanEditBlueprint() const
{
	const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
	return lEditor && lEditor->GetOpenMethod() == EAssetOpenMethod::Edit && !GEditor->PlayWorld
		&& !lEditor->GetTabManager()->IsReadOnly() && m_WorkingAsset.IsValid();
}

TSharedPtr<SWidget> SBlueprintDiffEdit::DoBuildChangeMenu()
{
	const TArray<FChangePtr> lSelected = m_ChangeList->GetSelectedItems();
	if (lSelected.IsEmpty() || !m_RevisionAsset || m_RevisionRequest.IsValid() || !CanEditBlueprint())
		return nullptr;

	const FChangePtr & lChange = lSelected[0];
	const bool lGraphChange = lChange->LocalVariable.CanRevert() || lChange->GraphRevert.Kind != EBlueprintGraphRevertKind::None;
	if (!lGraphChange && lChange->Setting.Kind == EBlueprintSettingKind::None)
		return nullptr;

	FMenuBuilder lMenu(true, nullptr);
	lMenu.AddMenuEntry(lGraphChange ? LOCTEXT("RevertGraphChangeMenu", "Revert This Change")
			: LOCTEXT("RevertSettingMenu", "Revert to Compared Revision"),
		LOCTEXT("RevertSettingTip", "Restore this value or member from the displayed revision. You can undo this action."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateSP(this, &SBlueprintDiffEdit::DoRevertChange,
			lChange, TWeakObjectPtr<UBlueprint>(Cast<UBlueprint>(m_RevisionAsset.Get())))));
	return lMenu.MakeWidget();
}

void SBlueprintDiffEdit::DoRevertChange(FChangePtr aChange, TWeakObjectPtr<UBlueprint> aRevision)
{
	if (!aRevision.IsValid() || Cast<UBlueprint>(m_RevisionAsset.Get()) != aRevision.Get() || m_RevisionRequest.IsValid() || !CanEditBlueprint())
		return;
	FText lError;
	TArray<FBlueprintRevertIssue> lIssues;
	bool lReverted;
	if (aChange->LocalVariable.CanRevert())
		lReverted = BlueprintDiffModel::RevertLocalVariable(Cast<UBlueprint>(m_WorkingAsset.Get()), aRevision.Get(), aChange->Graphs,
			aChange->LocalVariable, lError, lIssues);
	else if (aChange->GraphRevert.Kind != EBlueprintGraphRevertKind::None)
		lReverted = BlueprintDiffModel::RevertGraphChange(Cast<UBlueprint>(m_WorkingAsset.Get()), aRevision.Get(), aChange->Graphs,
			aChange->RevisionNode, aChange->WorkingNode, aChange->GraphRevert, lError, lIssues);
	else
		lReverted = BlueprintDiffModel::RevertSetting(Cast<UBlueprint>(m_WorkingAsset.Get()), aRevision.Get(), aChange->Setting, lError);
	if (!lReverted)
	{
		if (!lIssues.IsEmpty())
		{
			TArray<FText> lDescriptions;
			for (const FBlueprintRevertIssue & lIssue : lIssues)
				lDescriptions.Add(lIssue.Description);

			const FText lReport = FText::Format(LOCTEXT("RevertBlockedByGraph",
				"Resolve these issues before reverting this change.\n\n{0}\n\nOpen the first issue in the working Blueprint?"),
				FText::Join(FText::FromString(TEXT("\n\n")), lDescriptions));
			if (FMessageDialog::Open(EAppMsgType::YesNo, lReport) == EAppReturnType::Yes)
			{
				UEdGraphNode * const lNode = lIssues[0].Node.Get();
				const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
				if (lNode && lEditor)
				{
					if (const TSharedPtr<SGraphEditor> lGraph = lEditor->OpenGraphAndBringToFront(lNode->GetGraph(), false))
						lGraph->JumpToNode(lNode);
				}
			}
		}
		else if (!lError.IsEmpty())
			FMessageDialog::Open(EAppMsgType::Ok, lError);
		return;
	}

	m_RefreshAt = 0.0;
	DoRebuildGraphList();
}

bool SBlueprintDiffEdit::CanRevertFunction(const FGraphPtr & aGraph) const
{
	if (m_RevisionRequest.IsValid() || !aGraph || aGraph->Section != EBlueprintDiffSection::Graph
		|| !m_RevisionAsset.IsValid() || !m_WorkingAsset.IsValid())
		return false;

	if (!CanEditBlueprint())
		return false;

	const UEdGraph * const lOldGraph = aGraph->Root.Revision.Get();
	const UEdGraph * const lWorkingGraph = aGraph->Root.Working.Get();
	return (lOldGraph || lWorkingGraph)
		&& (!lOldGraph || BlueprintDiffFunction::IsFunction(Cast<UBlueprint>(m_RevisionAsset.Get()), lOldGraph))
		&& (!lWorkingGraph || BlueprintDiffFunction::IsFunction(Cast<UBlueprint>(m_WorkingAsset.Get()), lWorkingGraph));
}

TSharedPtr<SWidget> SBlueprintDiffEdit::DoBuildGraphMenu()
{
	const TArray<FGraphPtr> lSelected = m_GraphList->GetSelectedItems();
	if (lSelected.IsEmpty() || !CanRevertFunction(lSelected[0]))
		return nullptr;

	const FGraphPtr lGraph = lSelected[0];
	FMenuBuilder lMenu(true, nullptr);
	lMenu.AddMenuEntry(LOCTEXT("RevertMenu", "Revert Function to Compared Revision"),
		LOCTEXT("RevertTip", "Restore this function from the displayed revision. A function added in the workspace will be removed. Undo is available."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateSP(this, &SBlueprintDiffEdit::DoRevertFunction, lGraph, TWeakObjectPtr<UBlueprint>(Cast<UBlueprint>(m_RevisionAsset.Get())))));
	return lMenu.MakeWidget();
}

void SBlueprintDiffEdit::DoRevertFunction(FGraphPtr aGraph, TWeakObjectPtr<UBlueprint> aRevision)
{
	if (Cast<UBlueprint>(m_RevisionAsset.Get()) != aRevision.Get() || !CanRevertFunction(aGraph))
		return;

	UEdGraph * const lWorkingGraph = aGraph->Root.Working.Get();
	const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
	if (lWorkingGraph && lEditor->GetFocusedGraph() == lWorkingGraph)
	{
		if (const TSharedPtr<SGraphEditor> lGraphEditor = lEditor->OpenGraphAndBringToFront(lWorkingGraph, false))
			lGraphEditor->ClearSelectionSet();
	}

	FText lError;
	if (!BlueprintDiffFunction::Revert(Cast<UBlueprint>(m_WorkingAsset.Get()), Cast<UBlueprint>(m_RevisionAsset.Get()),
		lWorkingGraph, aGraph->Root.Revision.Get(), lError))
	{
		FMessageDialog::Open(EAppMsgType::Ok, lError);
		return;
	}
	m_RefreshAt = 0.0;
	DoRebuildGraphList();
}

bool SBlueprintDiffEdit::CanCopyRevisionNodes() const
{
	if (m_RevisionGraphEditor)
	{
		for (UObject * const lItem : m_RevisionGraphEditor->GetSelectedNodes())
		{
			const UEdGraphNode * const lNode = Cast<UEdGraphNode>(lItem);
			if (lNode && lNode->CanDuplicateNode())
				return true;
		}
	}
	return false;
}

void SBlueprintDiffEdit::DoCopyRevisionNodes()
{
	TSet<UObject *> lCopy;
	for (UObject * const lItem : m_RevisionGraphEditor->GetSelectedNodes())
	{
		UEdGraphNode * const lNode = Cast<UEdGraphNode>(lItem);
		if (lNode && lNode->CanDuplicateNode())
			lCopy.Add(lNode);
	}
	FString lText;
	FEdGraphUtilities::ExportNodesToText(lCopy, lText);
	FPlatformApplicationMisc::ClipboardCopy(*lText);
}

void SBlueprintDiffEdit::DoOnBlueprintChanged(UBlueprint * aBlueprint)
{
	DoQueueRefresh();
}

void SBlueprintDiffEdit::DoOnGraphChanged(const FEdGraphEditAction & aAction)
{
	DoQueueRefresh();
}

void SBlueprintDiffEdit::DoOnObjectModified(UObject * aObject)
{
	if (const UBlueprint * const lBlueprint = Cast<UBlueprint>(m_WorkingAsset.Get()))
	{
		const UObject * const lDefaults = DiffUtils::GetCDO(lBlueprint);
		if (aObject == lBlueprint || aObject->IsIn(lBlueprint) || (lDefaults && (aObject == lDefaults || aObject->IsIn(lDefaults))))
			DoQueueRefresh();
	}
	else if (const TSharedPtr<IMaterialEditor> lEditor = m_MaterialEditor.Pin(); lEditor && aObject && m_RevisionAsset)
	{
		const UMaterialInterface * const lLive = lEditor->GetMaterialInterface();
		const auto * const lInstanceEditor = aObject->IsA<UMaterialEditorInstanceConstant>()
			? CastChecked<UMaterialEditorInstanceConstant>(aObject) : aObject->GetTypedOuter<UMaterialEditorInstanceConstant>();
		if (lLive && (aObject == m_WorkingAsset.Get() || aObject == lLive || aObject->IsIn(lLive)
			|| (lInstanceEditor && lInstanceEditor->SourceInstance.Get() == lLive)))
			DoQueueRefresh();
	}
}

void SBlueprintDiffEdit::DoOnObjectTransacted(UObject * aObject, const FTransactionObjectEvent & aEvent)
{
	DoOnObjectModified(aObject);
}

void SBlueprintDiffEdit::DoQueueRefresh()
{
	constexpr double REFRESH_DELAY = 0.12;
	m_RefreshAt = FPlatformTime::Seconds() + REFRESH_DELAY;
}

void SBlueprintDiffEdit::Tick(const FGeometry & aGeometry, double aTime, float aDelta)
{
	SCompoundWidget::Tick(aGeometry, aTime, aDelta);
	if (!m_HostTab.IsValid())
		return;

	if (aTime >= m_NextHistoryCheck || m_RevisionRequest.IsReady() || m_LatestGitRevision.IsReady() || m_GitHistoryRequest.IsReady())
	{
		m_NextHistoryCheck = aTime + 0.5;
		DoUpdateHistory();
	}
	DoProcessGitHistory();
	if (m_RevisionRequest.IsReady())
		DoFinishRevision();

	if (m_RefreshAt > 0.0 && FPlatformTime::Seconds() >= m_RefreshAt)
	{
		m_RefreshAt = 0.0;
		DoRebuildGraphList();
	}

	const TSharedPtr<IBlueprintEditor> lEditor = m_Editor.Pin();
	const FName lMode = lEditor ? lEditor->GetCurrentMode() : NAME_None;
	UEdGraph * const lFocusedGraph = lEditor && lMode != DESIGNER_MODE
		? lEditor->GetFocusedGraph() : DoGetActiveMaterialGraph();
	if (!lEditor && !lFocusedGraph)
		return;
	if (m_LastFocusedWorkingGraph.Get() == lFocusedGraph && m_LastWorkingMode == lMode)
		return;

	if (lEditor)
		DoRememberWorkingTab(*lEditor);
	else
		m_LastFocusedWorkingGraph = lFocusedGraph;
	for (const FGraphPtr & lRow : m_Graphs)
	{
		if (const FBlueprintGraphPair * const lPair = FindWorkingGraph(*lRow, lFocusedGraph))
		{
			if (m_SelectedGraph != lRow)
			{
				m_GraphList->SetSelection(lRow, ESelectInfo::Direct);
				m_GraphList->RequestScrollIntoView(lRow);
			}
			else if (*lPair != m_DisplayedGraphs)
			{
				DoShowGraphPair(*lPair, false);
				DoFocusFirstChange();
			}
			DoRememberDiffTab();
			return;
		}
	}

	DoCancelPendingFocus();
	DoSetGraphLock(nullptr);
	DoSetWorkingGraphEditor(nullptr);
	if (lFocusedGraph && m_SelectedGraph && m_SelectedGraph->Section == EBlueprintDiffSection::Graph)
		m_GraphList->ClearSelection();
}

#undef LOCTEXT_NAMESPACE
