#include <cmath>
#include <limits>
#include <TMath.h>

#include "NLogger.h"
#include "NParameterRanges.h"

/// \cond CLASSIMP
ClassImp(Ndmspc::NParameterRanges);
/// \endcond

namespace Ndmspc {

NParameterRanges::NParameterRanges() : TNamed("parameterRanges", "Parameter ranges") {}

NParameterRanges::NParameterRanges(const char * name, const char * title) : TNamed(name, title) {}

NParameterRanges::~NParameterRanges() = default;

void NParameterRanges::Print(Option_t * /*option*/) const
{
  ///
  /// Print every recorded range
  ///

  NLogInfo("NParameterRanges: %s (%zu parameter(s))", GetName(), fRanges.size());
  for (auto & [name, range] : fRanges) {
    NLogInfo("  %-24s [%.6g, %.6g]", name.c_str(), range.min, range.max);
  }
}

bool NParameterRanges::Add(const std::string & name, Double_t value)
{
  ///
  /// Extend the recorded range of a parameter with a value
  ///

  if (!std::isfinite(value)) return false;

  auto it = fRanges.find(name);
  if (it == fRanges.end()) {
    fRanges[name] = Range{value, value};
    return true;
  }

  bool changed = false;
  if (value < it->second.min) {
    it->second.min = value;
    changed        = true;
  }
  if (value > it->second.max) {
    it->second.max = value;
    changed        = true;
  }
  return changed;
}

bool NParameterRanges::Merge(const NParameterRanges * other)
{
  ///
  /// Take the ranges of another object into this one (the union of both)
  ///

  if (other == nullptr) return false;

  bool changed = false;
  for (auto & [name, range] : other->fRanges) {
    if (Add(name, range.min)) changed = true;
    if (Add(name, range.max)) changed = true;
  }
  return changed;
}

Bool_t NParameterRanges::Has(const std::string & name) const
{
  ///
  /// Whether a parameter has a recorded range
  ///

  return fRanges.find(name) != fRanges.end() ? kTRUE : kFALSE;
}

Double_t NParameterRanges::GetMin(const std::string & name) const
{
  ///
  /// Get the lowest recorded value of a parameter
  ///

  auto it = fRanges.find(name);
  if (it == fRanges.end()) return TMath::QuietNaN();
  return it->second.min;
}

Double_t NParameterRanges::GetMax(const std::string & name) const
{
  ///
  /// Get the highest recorded value of a parameter
  ///

  auto it = fRanges.find(name);
  if (it == fRanges.end()) return TMath::QuietNaN();
  return it->second.max;
}

std::vector<std::string> NParameterRanges::GetNames() const
{
  ///
  /// Get the recorded parameter names
  ///

  std::vector<std::string> names;
  names.reserve(fRanges.size());
  for (auto & [name, range] : fRanges) names.push_back(name);
  return names;
}

void NParameterRanges::ClearRanges()
{
  ///
  /// Drop every recorded range
  ///

  fRanges.clear();
}

} // namespace Ndmspc
