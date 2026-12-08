# Blueprint Diff & Edit

An Unreal Editor plugin for reviewing a source-control revision beside an editable Blueprint, Widget Blueprint, Material, or Material Instance. All four use the same comparison layout beside their native editors.

## Requirements

- Unreal Engine 5.6.1 on Windows was tested with Win64 Development Editor.
- Visual Studio 2022 with Desktop development with C++ and the Windows SDK for building from source.
- Git with the `--attr-source` option for revision history and default branch comparison. The built-in Unreal Git provider is supported. Install Git LFS when the repository tracks Blueprint assets through LFS. Git 2.54 and Git LFS 3.7 were tested.

## Build and install into Unreal Engine

Run `BuildAndInstall.bat` from the checkout. It builds the plugin for Win64 using Unreal Automation Tool.

- From a checkout inside `Engine/Plugins`, the batch uses that engine and installs the build into the same plugin folder. The checkout keeps its original `.uplugin` and source files.
- From an external checkout, the batch finds the Epic Games Launcher installation of Unreal Engine 5.6 and installs to `Engine/Plugins/Marketplace/BlueprintDiffEdit`.

Keep one copy of Blueprint Diff & Edit per engine. If another copy is present, the batch prints its path and stops before building.

You can specify an engine installation on the command line or set `UE_ROOT`.

```bat
BuildAndInstall.bat "<Unreal Engine installation folder>"
```

The script publishes the new module manifest after copying the package. Existing editor sessions can continue using their loaded DLL until restart.

## Install into a single project from source

Copy `BlueprintDiffEdit.uplugin` and the `Source/` directory into `<Project>/Plugins/BlueprintDiffEdit/`, then build the project's Editor target and open the project. If the engine already has the same plugin installed, use one installation for that project.

## Use the diff

1. Open a supported asset and click **Diff & Edit** on the toolbar, or use the Content Browser context menu. This opens the comparison beside the standalone asset editor.
2. Open the revision dropdown. With Git, the latest available snapshot can open while the list loads. The list follows file renames, and entries show the revision ID, subject, author and date when available.
3. Choose **Compare with default branch** to use the local `origin/HEAD` ref, with fallbacks to tracked and local `master` or `main`. Git LFS can download required asset objects.
4. Select a changed function, Event Graph, Construction Script, macro or Blueprint Settings in the left column. Pan or zoom either graph to move both views together. Drag the dividers to resize the panes. Sizes are shared across Blueprints in the project.

In **Blueprint Settings**, selecting a variable or event dispatcher also selects it in the working editor's **My Blueprint** panel. Edit the working default directly below the change list. Right-click a setting and choose **Revert to Compared Revision** to restore it. The action supports Undo. A struct or collection is restored as one property.
5. Right-click a changed top-level function and select **Revert Function to Compared Revision**. Revert blocks cases that would change other graphs or leave unresolved calls. Use Undo to reverse a revert and Save to write the working Blueprint.

Selecting a function in the diff also selects it in **My Blueprint → Functions**. The change list shows previous and current values for function flags, settings such as **Category**, **Description** and **Field Notify**, and custom metadata. It also shows changes to signature parameters, including their types, defaults and order. The **Compiled** label identifies flag changes found in the generated functions stored with both revisions.

**Diff & Edit** shares pane sizes and the **All**, **Staged**, or **Working** filter across the project. It remembers the active graph tab and selected comparison row for each Blueprint.

In a Widget Blueprint, opening **Diff & Edit** switches the working editor to **Graph**. Select **Widgets** to inspect the hierarchy, properties and layout slots. The revision pane shows the historical layout using Unreal’s UMG design-time preview, alongside revision and working values. Named slots follow the historical layout. Selecting a change locates the widget in the working Designer when it still exists.

## Browse changed files

Open **Tools → Revision Control → Git Changes** in the Level Editor. The list groups `.uasset` and C/C++ changes from the current project's Content, Source and Plugins folders. Use **All**, **Staged**, or **Working**, and search by file name or path. Resize or hide the filter sidebar. Click the plus icon to stage a file's saved working changes. Double-click a supported asset to open **Diff & Edit** with the saved project pane sizes. Other files open in their usual editor. The diff shows the project changes below the changed functions and highlights its current asset.

Right-click an asset and select **Browse to Asset** to highlight the asset in the Content Browser. **Stage File** stages the selected file's saved changes. **Revert File to HEAD** discards its staged and working changes after confirmation. The menu offers a separate removal action for untracked files.

In **Diff & Edit**, use **Stage** next to the revision selector to stage saved changes to the open asset.

## Compare materials

Open **Diff & Edit** and select **Material Graph** or **Material Settings** in the section list. Material graph changes appear as you edit in the native editor, before **Apply**. Selecting a graph change locates the node. Hover over a changed property to see its revision and working values. Material Instances show changed overrides in the same value comparison pane used by Blueprint settings. Edit the working values in the native editor and use **Apply** and **Save** as usual.

## License

Blueprint Diff & Edit is licensed under the MIT License. See [LICENSE](LICENSE). Unreal Engine is subject to the [Unreal Engine EULA](https://www.unrealengine.com/eula/unreal).
