#pragma once

#include "BlueprintDiffModel.h"

class UMaterial;
class UMaterialInterface;

namespace MaterialDiffModel
{
	bool Supports(const UObject * aObject);
	FBlueprintGraphChange FindChangedGraphs(UMaterial & aRevision, UMaterial & aWorking, FBlueprintGraphDiffs & aDiffs);
}
