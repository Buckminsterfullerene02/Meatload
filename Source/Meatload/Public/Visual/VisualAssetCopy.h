// Entry points for rebuilding editable animation sequences and skeletal meshes from cooked ones

#pragma once

#include "CoreMinimal.h"

class UAnimSequence;
class UPackage;
class USkeletalMesh;

namespace UE::Meatload
{
	/** Create an uncooked copy of a cooked animation sequence. Returns null and fills OutError on failure */
	MEATLOAD_API UAnimSequence* CreateAnimSequenceCopy(UAnimSequence* Source, UPackage* Package, FName AssetName, FText& OutError);

	/** Create an uncooked copy of a cooked skeletal mesh. Returns null and fills OutError on failure */
	MEATLOAD_API USkeletalMesh* CreateSkeletalMeshCopy(USkeletalMesh* Source, UPackage* Package, FName AssetName, FText& OutError);
}
