#ifndef Ndmspc_NParameterRanges_H
#define Ndmspc_NParameterRanges_H

#include <TNamed.h>
#include <map>
#include <string>
#include <vector>

namespace Ndmspc {

///
/// \class NParameterRanges
///
/// \brief The min/max every parameter covered while a tree was filled
///
/// Kept beside the tree (its user info) rather than inside NParameters: a reader looking at parameter
/// values does not carry these along, and a file written before this existed simply has no object.
/// The ranges make an accumulation histogram (a systematics scan, a spectra plot) possible without
/// hand-deriving bounds from the data, and without them the range is a choice each config repeats.
///
/// The state is a name -> {min, max} map, so it survives a tree whose parameters are stored in a
/// different order and merges by name when worker files are combined.
///
class NParameterRanges : public TNamed {
  public:
  /// One parameter's covered interval. Public because ROOT's dictionary has to name it.
  struct Range {
    Double_t min{0.0}; ///< Lowest value seen
    Double_t max{0.0}; ///< Highest value seen
  };

  NParameterRanges();
  NParameterRanges(const char * name, const char * title = "Parameter ranges");
  virtual ~NParameterRanges();

  /**
   * @brief Print every recorded range.
   * @param option Optional ROOT print option (unused).
   */
  virtual void Print(Option_t * option = "") const override;

  /**
   * @brief Extend the recorded range of a parameter with a value.
   *
   * A non-finite value is ignored, so a parameter that a point never filled does not poison its
   * range. The first finite value seen sets both ends.
   *
   * @param name Parameter name.
   * @param value Value to include in the range.
   * @return True when the range changed.
   */
  bool Add(const std::string & name, Double_t value);

  /**
   * @brief Take the ranges of another object into this one.
   *
   * The result is the union: the lowest minimum and the highest maximum of the two. Used when worker
   * files are merged, where each worker saw part of the parameters.
   *
   * @param other Ranges to merge in.
   * @return True when at least one range changed.
   */
  bool Merge(const NParameterRanges * other);

  /**
   * @brief Whether a parameter has a recorded range.
   * @param name Parameter name.
   * @return True when the name is known.
   */
  Bool_t Has(const std::string & name) const;

  /**
   * @brief Get the lowest recorded value of a parameter.
   * @param name Parameter name.
   * @return Lowest value, or a quiet NaN when the parameter has no range.
   */
  Double_t GetMin(const std::string & name) const;

  /**
   * @brief Get the highest recorded value of a parameter.
   * @param name Parameter name.
   * @return Highest value, or a quiet NaN when the parameter has no range.
   */
  Double_t GetMax(const std::string & name) const;

  /**
   * @brief Get the recorded parameter names, sorted.
   * @return Parameter names that have a range.
   */
  std::vector<std::string> GetNames() const;

  /**
   * @brief Number of parameters with a recorded range.
   * @return Parameter count.
   */
  size_t GetNParameters() const { return fRanges.size(); }

  /// @brief Drop every recorded range.
  void ClearRanges();

  private:
  std::map<std::string, Range> fRanges; ///< Parameter name -> covered interval

  /// \cond CLASSIMP
  ClassDefOverride(NParameterRanges, 1);
  /// \endcond
};

} // namespace Ndmspc
#endif
