#ifndef Ndmspc_NGnTree_H
#define Ndmspc_NGnTree_H
#include <TObject.h>
#include <THnSparse.h>
#include <TH1.h>
#include <TH2.h>
#include <TH3.h>
#include <TObject.h>
#include <atomic>
#include <vector>
#include "NBinning.h"
#include "NParameters.h"
#include "NStorageTree.h"
// #include "NBinningPoint.h"

namespace Ndmspc {

/**
 * @brief Function pointer type for processing sparse nodes in the tree.
 *
 * This function is expected to process a binning point and two lists, with an additional integer parameter.
 *
 * @param Ndmspc::NBinningPoint* Pointer to the binning point to process.
 * @param TList* Pointer to the first list involved in processing.
 * @param TList* Pointer to the second list involved in processing.
 * @param int Additional integer parameter for processing.
 */
using NHnSparseProcessFuncPtr = void (*)(Ndmspc::NBinningPoint *, TList *, TList *, int);

/**
 * @brief Function pointer type for processing binning points and lists.
 *
 * This type defines a pointer to a function that processes a binning point and two lists,
 * along with an integer parameter.
 *
 * @param Ndmspc::NBinningPoint* Pointer to a binning point object.
 * @param TList*                 Pointer to the first list.
 * @param TList*                 Pointer to the second list.
 * @param int                    An integer parameter for processing.
 */
using NGnProcessFuncPtr = void (*)(Ndmspc::NBinningPoint *, TList *, TList *, int);

/**
 * @brief Function pointer type for the beginning of a tree operation.
 *
 * This function pointer is used to define a callback that operates on a binning point,
 * a list, and an integer parameter. It is typically called at the start of a tree-related
 * process or iteration.
 *
 * @param Ndmspc::NBinningPoint* Pointer to a binning point structure.
 * @param int An integer parameter, typically used for indexing or counting.
 */
using NGnBeginFuncPtr = void (*)(Ndmspc::NBinningPoint *, int);

/**
 * @brief Function pointer type for termination functions used in NGnTree.
 *
 * This function is called to perform termination operations on a binning point.
 *
 * @param binningPoint Pointer to the Ndmspc::NBinningPoint object.
 * @param flag An integer flag for custom behavior.
 */
using NGnEndFuncPtr = void (*)(Ndmspc::NBinningPoint *, int);

/**
 * @class NGnTree
 * @brief NDMSPC tree object for managing multi-dimensional data storage and processing.
 *
 * Provides methods for construction, printing, playing, processing, projections, and access to binning,
 * storage, outputs, and input trees. Supports opening from files/trees, entry management, and integration
 * with NBinning and NStorageTree.
 *
 * @author Martin Vala <mvala@cern.ch>
 */
class NGnNavigator;
class NGnTree : public TObject {
  public:
  /**
   * @brief Default constructor.
   */
  NGnTree();

  /**
   * @brief Constructor from vector of axes.
   * @param axes Vector of TAxis pointers.
   * @param filename Optional file name.
   * @param treename Optional tree name (default: "ngnt").
   */
  NGnTree(std::vector<TAxis *> axes, std::string filename = "", std::string treename = "ngnt");

  /**
   * @brief Constructor from TObjArray of axes.
   * @param axes TObjArray of axes.
   * @param filename Optional file name.
   * @param treename Optional tree name (default: "ngnt").
   */
  NGnTree(TObjArray * axes, std::string filename = "", std::string treename = "ngnt");

  /**
   * @brief Constructor from another NGnTree.
   * @param ngnt Pointer to NGnTree object.
   * @param filename Optional file name.
   * @param treename Optional tree name (default: "ngnt").
   */
  NGnTree(NGnTree * ngnt, std::string filename = "", std::string treename = "ngnt");

  /**
   * @brief Constructor from NBinning and NStorageTree.
   * @param binning Pointer to NBinning object.
   * @param treeStorage Pointer to NStorageTree object.
   */
  NGnTree(NBinning * binning, NStorageTree * treeStorage);

  /**
   * @brief Constructs an NGnTree object from a THnSparse histogram.
   *
   * @param hns Pointer to the input THnSparse histogram.
   * @param parameterAxis Optional name of the parameter axis
   * @param outFileName Name of the output file to store the imported tree (default: "/tmp/ngnt_imported.root").
   * @param cfg Optional JSON configuration object (default: empty object).
   */
  NGnTree(THnSparse * hns, std::string parameterAxis, const std::string & outFileName = "/tmp/ngnt_imported.root",
          json cfg = json::object());

  /**
   * @brief Destructor.
   */
  virtual ~NGnTree();

  /**
   * @brief Print tree information.
   * @param option Print options.
   */
  virtual void Print(Option_t * option = "") const override;

  /**
   * @brief Draws the tree object.
   *
   * This method overrides the base class Draw function to provide
   * custom drawing logic for the NGnTree object.
   *
   * @param option Optional string to specify drawing options.
   */
  virtual void Draw(Option_t * option = "") override;

  /**
   * @brief Play tree data with optional binning and output point IDs.
   * @param timeout Timeout in seconds.
   * @param binning Binning name.
   * @param outputPointIds Vector of output point IDs.
   * @param ranges Vector of ranges for axes.
   * @param option Play options.
   */
  void Play(int timeout = 0, std::string binning = "", std::vector<int> outputPointIds = {0},
            std::vector<std::vector<int>> ranges = {}, Option_t * option = "");

  /**
   * @brief Get pointer to binning object.
   * @return Pointer to NBinning.
   */
  NBinning * GetBinning() const { return fBinning; }

  /**
   * @brief Set binning object pointer.
   * @param binning Pointer to NBinning.
   */
  void SetBinning(NBinning * binning) { fBinning = binning; }

  /**
   * @brief Get pointer to storage tree object.
   * @return Pointer to NStorageTree.
   */
  NStorageTree * GetStorageTree() const { return fTreeStorage; }

  /**
   * @brief Get outputs map.
   * @return Map of output names to TList pointers.
   */
  std::map<std::string, TList *> GetOutputs() const { return fOutputs; }

  /**
   * @brief Get output list by name.
   * @param name Output name (optional).
   * @return Pointer to TList.
   */
  TList * GetOutput(std::string name = "");

  /**
   * @brief Set outputs map.
   * @param outputs Map of output names to TList pointers.
   */
  void SetOutputs(std::map<std::string, TList *> outputs) { fOutputs = outputs; }

  /**
   * @brief Get pointer to input NGnTree.
   * @return Pointer to NGnTree.
   */
  NGnTree * GetInput() const { return fInput; }

  /**
   * @brief Set input NGnTree pointer.
   * @param input Pointer to NGnTree.
   */
  void SetInput(NGnTree * input) { fInput = input; }

  /**
   * @brief Returns the navigator associated with this tree.
   * @return Pointer to the NGnNavigator instance.
   */
  NGnNavigator * GetNavigator() const { return fNavigator; }

  /**
   * @brief Sets the navigator for this tree.
   * @param navigator Pointer to the NGnNavigator instance to associate.
   */
  void SetNavigator(NGnNavigator * navigator);

  /**
   * @brief Checks if the tree is a pure copy.
   *
   * @return true if the tree is a pure copy, false otherwise.
   */
  bool IsPureCopy() const { return fIsPureCopy; }

  /**
   * @brief Sets the pure copy status of the tree.
   *
   * @param val Boolean value to set the pure copy status.
   */
  void SetIsPureCopy(bool val) { fIsPureCopy = val; }

  /**
   * @brief Get number of entries in storage tree.
   * @return Number of entries.
   */
  Long64_t GetEntries() const { return fTreeStorage ? fTreeStorage->GetEntries() : 0; }

  /**
   * @brief Get entry by index.
   * @param entry Entry index.
   * @param checkBinningDef Check binning definition.
   * @return Status code.
   */
  Int_t GetEntry(Long64_t entry, bool checkBinningDef = true);

  /**
   * @brief Retrieves the entry corresponding to the specified range.
   *
   * @param range A vector of vectors of integers specifying the range for each dimension.
   * @param checkBinningDef If true, checks the binning definition before retrieving the entry (default: true).
   * @return Int_t The index of the entry corresponding to the given range.
   */
  Int_t GetEntry(std::vector<std::vector<int>> range, bool checkBinningDef = true);

  /**
   * @brief Close the tree, optionally writing data.
   * @param write If true, write data before closing.
   * @return True if closed successfully.
   */
  bool Close(bool write = false);

  /**
   * @brief Process tree data using a function pointer and configuration.
   * @param func Processing function pointer.
   * @param cfg JSON configuration object.
   * @param binningName Binning name.
   * @param beginFunc Optional function called at the start of processing (may be nullptr).
   * @param endFunc Optional function called at the end of processing (may be nullptr).
   * @return True if processed successfully.
   */
  bool Process(NGnProcessFuncPtr func, const json & cfg = json::object(), std::string binningName = "",
               NGnBeginFuncPtr beginFunc = nullptr, NGnEndFuncPtr endFunc = nullptr);

  /**
   * @brief Process tree data using a function pointer and definition names.
   * @param func Processing function pointer.
   * @param defNames Vector of definition names.
   * @param cfg JSON configuration object.
   * @param binningIn Pointer to NBinning object.
   * @param beginFunc Optional function called at the start of processing (may be nullptr).
   * @param endFunc Optional function called at the end of processing (may be nullptr).
   * @return True if processed successfully.
   */
  bool Process(NGnProcessFuncPtr func, const std::vector<std::string> & defNames, const json & cfg = json::object(),
               NBinning * binningIn = nullptr, NGnBeginFuncPtr beginFunc = nullptr, NGnEndFuncPtr endFunc = nullptr);

  /**
   * @brief Set the macro(s) that TCP workers should load when bootstrapping.
   *
   * Call this before Process() on the supervisor side. The macro list is sent
   * to each worker via the CONFIG bootstrap message so workers do not need to
   * be started with \c --macro on the command line.
   *
   * @param macroList Comma-separated list of macro file paths or URLs.
   */
  void SetWorkerMacro(const std::string & macroList) { fWorkerMacroList = macroList; }

  /**
   * @brief Project tree data using configuration and binning name.
   * @param cfg JSON configuration object.
   * @param binningName Binning name.
   * @return Pointer to TList of projected objects.
   */
  TList * Projection(const json & cfg, std::string binningName = "");
  /**
   * @brief Reshape the tree's binning into a navigator hierarchy.
   *
   * This is the usual way to prepare a tree for display: it groups the definition's variable axes into
   * layers and builds one navigator node per filled bin of each layer, with the analysis objects and
   * parameters attached at the deepest layer. See NGnNavigator for what the resulting tree contains.
   *
   * A reshape reads the tree entry by entry and can take minutes on a real analysis file. It is the one
   * heavy operation that reports what it is doing: with run output on (`NDMSPC_LOG_RUN=1`, or for the
   * duration of an `ndmspc/ngnt/reshape` request) it prints one progress bar per layer. Its first layer
   * is reshaped on several threads when they are available; `NDMSPC_NAV_WORKERS` sets how many, and `1`
   * forces the serial path.
   *
   * The caller owns the result and must delete it. A cancelled reshape (see `NCancellation`) returns a
   * partially built navigator; callers that offer cancellation should check `NCancellation::IsCancelled`
   * and discard it, as the HTTP handler does.
   *
   * @param binningName Name of binning definition (empty = the current one).
   * @param levels Layers of axis indices, outermost first, e.g. `{{0}, {1, 2}}`; empty means all
   *        variable axes as one layer (up to three of them).
   * @param level Current level (default: 0).
   * @param ranges Map of ranges for axes.
   * @param rangesBase Map of base ranges for axes.
   * @return The reshaped root navigator, or nullptr when the levels are refused.
   */
  NGnNavigator * Reshape(std::string binningName, std::vector<std::vector<int>> levels, int level = 0,
                         std::map<int, std::vector<int>> ranges = {}, std::map<int, std::vector<int>> rangesBase = {});
  /**
   * @brief Exports the resource_monitor statistics for the given binning into a
   *        temporary NGnTree ROOT file and returns the file path.
   *
   * Repeated calls with the same tree/binning/histogram state return the cached
   * file path without re-importing.  The returned NGnTree file can be opened
   * with NGnTree::Open() for further analysis.
   *
   * @param binningName Name of the binning whose resource_monitor is exported.
   *        If empty, the current definition name is used.
   * @return Full path to the exported ROOT file, or an empty string on failure.
   */
  std::string ExportResourceStatistics(std::string binningName = "");

  /**
   * @brief Returns a navigator for resource statistics based on binning and levels.
   *
   * Calls ExportResourceStatistics() internally and opens the resulting file.
   *
   * @param binningName Name of the binning scheme to use.
   * @param levels A vector of vectors specifying the levels for binning.
   * @param level The starting level (default is 0).
   * @param ranges Optional map specifying ranges for each level.
   * @param rangesBase Optional map specifying base ranges for each level.
   * @return Pointer to NGnNavigator configured for resource statistics.
   */
  NGnNavigator * GetResourceStatisticsNavigator(std::string binningName, std::vector<std::vector<int>> levels,
                                                int level = 0, std::map<int, std::vector<int>> ranges = {},
                                                std::map<int, std::vector<int>> rangesBase = {});
  /**
   * @brief Returns the parameters associated with this tree.
   * @return Pointer to NParameters object containing the tree's parameters.
   */
  NParameters * GetParameters() const { return fParameters; }

  /**
   * @brief Returns the min/max every parameter covered while the tree was filled.
   *
   * Recorded beside the tree as it is written, so a reader can size a histogram from what the data
   * actually holds instead of a bound supplied by hand. Null when the tree has no storage yet, and
   * empty (see NParameterRanges::GetNParameters) for a file written before ranges were recorded.
   *
   * @return Pointer to NParameterRanges, or nullptr when the storage tree is missing.
   */
  NParameterRanges * GetParameterRanges() const;

  /**
   * @brief Initializes the parameters for the tree using the provided parameter names.
   *
   * This function sets up the internal parameter structure based on the given list of parameter names.
   *
   * @param paramNames A vector of strings containing the names of the parameters to initialize.
   * @return true if initialization was successful, false otherwise.
   */
  bool InitParameters(const std::vector<std::string> & paramNames);

  /**
   * @brief Open NGnTree from file.
   * @param filename File name.
   * @param branches Branches to open.
   * @param treename Tree name (default: "ngnt").
   * @return Pointer to opened NGnTree.
   */
  static NGnTree * Open(const std::string & filename, const std::string & branches = "",
                        const std::string & treename = "ngnt");

  /**
   * @brief Open NGnTree from TTree.
   * @param tree Pointer to TTree.
   * @param branches Branches to open.
   * @param file Pointer to TFile.
   * @return Pointer to opened NGnTree.
   */
  static NGnTree * Open(TTree * tree, const std::string & branches = "", TFile * file = nullptr);

  /**
   * @brief Imports an NGnTree from a JSON configuration file.
   *
   * Reads the specified JSON file and constructs an NGnTree according to the
   * configuration and data sources described within it.
   *
   * @param jsonFile Path to the JSON file describing the import configuration.
   * @param filename Optional input ROOT file name. If empty, the 'filename' key
   *                 from the JSON configuration is used.
   * @param directory Optional directory inside the ROOT file prepended before
   *                  each object name. If empty, the 'directory' key from the JSON
   *                  configuration is used (default: top level).
   * @return A pointer to the imported NGnTree object, or nullptr on failure.
   */
  static NGnTree * Import(const std::string & jsonFile, const std::string & filename = "",
                          const std::string & directory = "");

  /**
   * @brief Imports an NGnTree from a configuration already in memory.
   *
   * The same work as the JSON-file overload, from a configuration the caller built itself — a form's
   * filled JSON, say — rather than from a JSON file. (A bare string literal is ambiguous at a call site
   * once this overload exists, since nlohmann's `json` also constructs from `const char *`: pass a
   * `std::string` to reach the file overload.)
   *
   * @param cfg The configuration, in the same shape the JSON file holds.
   * @param filename Optional input ROOT file name; empty takes the configuration's own.
   * @param directory Optional directory inside the ROOT file prepended before each object name.
   * @return A pointer to the imported NGnTree object, or nullptr on failure.
   */
  static NGnTree * Import(const json & cfg, const std::string & filename = "", const std::string & directory = "");

  /**
   * @brief Imports an NGnTree from a specified file.
   *
   * Searches for the file in the given path, using the provided headers, and imports the NGnTree.
   * Optionally, the imported tree can be saved to a specified output file.
   *
   * @param findPath The directory path to search for the file.
   * @param fileName The name of the file to import.
   * @param headers A vector of header strings to use during import.
   * @param params Optional vector of parameter names to import (default: empty).
   * @param filterAxes Optional map of axis names to allowed value lists for filtering (default: empty).
   * @param outFileName The output file name to save the imported tree (default: "/tmp/ngnt_imported.root").
   * @return A pointer to the imported NGnTree object, or nullptr on failure.
   */
  static NGnTree * ImportNgnt(const std::string & findPath, const std::string & fileName,
                              const std::vector<std::string> & headers, const std::vector<std::string> & params = {},
                              const std::map<std::string,std::vector<std::string>> & filterAxes = {},
                              const std::string & outFileName = "/tmp/ngnt_imported.root");

  /**
   * @brief Imports an NGnTree from a simple flat data file.
   *
   * Searches for the file in the given path and imports it into an NGnTree,
   * applying optional parameter and axis filters. Parameters are read from a
   * named histogram inside the file. The result can be saved to a specified
   * output ROOT file.
   *
   * @param findPath       The directory path to search for the file.
   * @param fileName       The name of the file to import.
   * @param headers        A vector of column header strings defining the axes.
   * @param params         Optional vector of parameter names to import (default: empty).
   * @param filterAxes     Optional map of axis names to allowed value lists for filtering (default: empty).
   * @param outFile        Output ROOT file path to save the imported tree (default: "/tmp/ngnt_imported.root").
   * @param paramsHistoName Name of the histogram inside the file that stores parameters (default: "hParameters").
   * @return A pointer to the imported NGnTree object, or nullptr on failure.
   */
  static NGnTree * ImportSimple(const std::string & findPath, const std::string & fileName,
                                const std::vector<std::string> & headers, const std::vector<std::string> & params = {},
                                const std::map<std::string,std::vector<std::string>> & filterAxes = {},
                                std::string                                   outFile    = "/tmp/ngnt_imported.root",
                                const std::string &                           paramsHistoName = "hParameters");

  /**
   * @brief Process nesting counter helpers.
   *
   * These functions track how many nested `Process()` calls are active
   * in the current process. Useful for selecting per-level configuration
   * (e.g. NDMSPC_MAX_PROCESSES colon-separated tokens).
   */
  static inline std::atomic<int> s_processNesting{0};
  /**
   * @brief Increment the per-process nesting counter for Process() invocations.
   *
   * This should be called at the beginning of a Process() invocation to
   * indicate one more nested processing level is active in this process.
   */
  static void IncProcessNesting() { s_processNesting.fetch_add(1, std::memory_order_relaxed); }

  /**
   * @brief Decrement the per-process nesting counter for Process() invocations.
   *
   * This should be called when a Process() invocation finishes to decrement
   * the active nesting level.
   */
  static void DecProcessNesting() { s_processNesting.fetch_sub(1, std::memory_order_relaxed); }

  /**
   * @brief Get current Process() nesting depth for this process.
   * @return Current nesting level (0 means no active Process() calls).
   */
  static int GetProcessNesting() { return s_processNesting.load(std::memory_order_relaxed); }

  /**
   * @brief Helper: build object path string from configuration and a binning point.
   * @param cfg Global configuration json (contains axes, defaults, filename, ...).
   * @param objCfg Object-specific configuration json (contains prefix, sufix, ...).
   * @param point Pointer to NBinningPoint providing bin/min/max/label access.
   * @return Constructed object path string to retrieve from file.
   */
  static std::string BuildObjectPath(const json & cfg, const json & objCfg, const NBinningPoint * point);

  protected:
  NBinning *                     fBinning{nullptr};      ///< Binning object
  NStorageTree *                 fTreeStorage{nullptr};  ///< Tree storage
  std::map<std::string, TList *> fOutputs;               ///< Outputs
  NGnTree *                      fInput{nullptr};        ///< Input NGnTree for processing
  NGnNavigator *                 fNavigator{nullptr};    ///<! Navigator object
  NParameters *                  fParameters{nullptr};   ///< Parameters object
  bool                           fOwnsBinning{true};     ///< True when fBinning is owned by this instance
  bool                           fOwnsTreeStorage{true}; ///< True when fTreeStorage is owned by this instance
  bool                           fIsPureCopy{false};     ///< Flag indicating pure copy mode
  std::string                    fWorkerMacroList;       ///< Comma-separated macro paths sent to TCP workers

  /// \cond CLASSIMP
  ClassDefOverride(NGnTree, 1);
  /// \endcond;
};
} // namespace Ndmspc
#endif
