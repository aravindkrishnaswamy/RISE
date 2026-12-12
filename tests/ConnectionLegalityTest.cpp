// Simulated grids produce scalar values only. Check both editor descriptor
// queries and references in documents with separate and colliding painter names.
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/SceneEditor/ConnectionLegality.h"
#include <algorithm>
#include <iostream>

using namespace RISE;
using namespace RISE::Cst;

int main()
{
	unsigned failures = 0;
	auto check = [&](bool condition, const std::string& message) {
		if (!condition) {
			std::cerr << "FAIL: " << message << '\n';
			++failures;
		}
	};

	const auto painter = ChunkCategory::Painter;
	for (const std::string keyword : {"scalar_painter", "simulated_grid_scalar_painter"}) {
		check(ProducesScalarPainter(keyword), keyword + " belongs to the scalar namespace");
		check(ConnectionLegality::OutputPipe(keyword, painter) == ParameterPipe::Scalar,
			keyword + " exposes a scalar pipe");
		check(!ConnectionLegality::IsColorCapable(keyword, painter) &&
			!ConnectionLegality::IsFunction2DCapable(keyword, painter),
			keyword + " has no colour or Function2D registration");
		check(ConnectionLegality::CheckConnectionByKeyword("rough_dielectric_material", "ior", keyword, painter).legal,
			keyword + " supplies a physical IOR");
		check(!ConnectionLegality::CheckConnectionByKeyword("lambertian_material", "reflectance", keyword, painter).legal,
			keyword + " cannot supply RGB reflectance");
	}

	const auto doc = ParseToCst(
		"RISE ASCII SCENE 7\n"
		"uniformcolor_painter\n{\nname paintRGB\ncolor 1 1 1\n}\n"
		"simulated_grid_scalar_painter\n{\nname shared\ncache volume\nchannel density\n}\n"
		"scalar_painter\n{\nname derived\nexpression sample_scalar(shared)\n}\n"
		"rough_dielectric_material\n{\nname glass\nior shared\n}\n"
		"lambertian_material\n{\nname paint\nreflectance paintRGB\n}\n");
	const auto grid = DocFindByName(doc, "simulated_grid_scalar_painter/shared");
	const auto glass = DocFindByName(doc, "rough_dielectric_material/glass");
	const auto paint = DocFindByName(doc, "lambertian_material/paint");
	const auto derived = DocFindByName(doc, "scalar_painter/derived");
	check(grid && glass && paint && derived, "grid fixture resolves the four named chunks");
	check(ConnectionLegality::CheckConnection(doc, glass, "ior", grid).legal &&
		!ConnectionLegality::CheckConnection(doc, paint, "reflectance", grid).legal,
		"the editor connects the declared grid only to scalar inputs");
	const auto closure = DocEditClosure(doc, grid);
	auto usesGrid = [&](NodeId id) { return std::find(closure.begin(), closure.end(), id) != closure.end(); };
	check(usesGrid(glass) && usesGrid(derived) && !usesGrid(paint), "grid closure respects the scalar namespace");

	std::vector<std::string> errors;
	const auto renamed = SerializeCst(DocRename(doc, grid, "mist", &errors));
	check(errors.empty() && renamed.find("sample_scalar(mist)") != std::string::npos &&
		renamed.find("ior mist") != std::string::npos &&
		renamed.find("reflectance paintRGB") != std::string::npos,
		"grid rename rewrites scalar references and leaves RGB references intact");
	// A plain painter reference cannot disambiguate a same-name
	// colour/scalar pair. The P1.4 rename guard must refuse atomically.
	const auto ambiguous = ParseToCst(
		"RISE ASCII SCENE 7\n"
		"uniformcolor_painter\n{\nname shared\ncolor 1 1 1\n}\n"
		"simulated_grid_scalar_painter\n{\nname shared\ncache volume\nchannel density\n}\n"
		"scalar_painter\n{\nname derived\nexpression sample_scalar(shared)\n}\n"
		"rough_dielectric_material\n{\nname glass\nior shared\n}\n"
		"lambertian_material\n{\nname paint\nreflectance shared\n}\n");
	const auto ambiguousGrid = DocFindByName(ambiguous, "simulated_grid_scalar_painter/shared");
	const auto aliases = DocEditClosure(ambiguous, ambiguousGrid);
	for (const auto* consumer : {"rough_dielectric_material/glass", "lambertian_material/paint", "scalar_painter/derived"}) {
		const auto node = DocFindByName(ambiguous, consumer);
		check(node && std::find(aliases.begin(), aliases.end(), node) != aliases.end(),
			std::string("conservative closure includes ") + consumer);
	}
	errors.clear();
	const auto refused = DocRename(ambiguous, ambiguousGrid, "mist", &errors);
	check(ambiguousGrid && !errors.empty() && SerializeCst(ambiguous) == SerializeCst(refused),
		"ambiguous grid rename is refused without mutation");
	std::cout << failures << " connection failures\n";
	return failures ? 1 : 0;
}
