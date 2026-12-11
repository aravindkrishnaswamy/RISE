#include "pch.h"
#include "CharBedColumn.h"
namespace RISE { namespace Simulation { namespace CharBed {
bool SweepFloorIrradiance(const ColumnGrid&,std::vector<double>&,std::string& error){error="not implemented";return false;}
bool DefaultMaterials(Materials&,std::string& error){error="not implemented";return false;}
double Enthalpy(const Materials&,const CellState&){return 0;}
bool AdvanceCell(const Materials&,const CellState&,const CellForcing&,const Options&,double,StepResult&,std::string& error){error="not implemented";return false;}
} } }
