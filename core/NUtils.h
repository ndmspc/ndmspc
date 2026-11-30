#ifndef NdmspcCoreNUtils_H
#define NdmspcCoreNUtils_H

#include <set>
#include <string>
#include <utility>
#include <vector>
#include <TFile.h>
#include <TCanvas.h>
#include <TAxis.h>
#include <TMacro.h>
#include <TH2.h>
#include <TH3.h>
#include <THnSparse.h>
#include <TBufferJSON.h>
#include <TString.h>
#include "NLogger.h"

namespace Ndmspc {

/// Default configuration of NUtils::FileToNGnTree() — the contents of
/// `macros/examples/merging/NFileToNGnTree.json`.
extern const json NFileToNGnTreeDefaults;

/// Default configuration of NUtils::NGnTreeMerge() — the contents of
/// `macros/examples/merging/NGnTreeMerge.json`.
extern const json NGnTreeMergeDefaults;

/// Default configuration of NUtils::NGnTreeBinning() — the contents of
/// `macros/examples/analysis/NGnTreeBinning.json`.
extern const json NGnTreeBinningDefaults;

///
/// \class NUtils
///
/// \brief Utility class providing static helper functions for file operations, histogram manipulations,
///        axis handling, string and vector utilities, JSON parsing, and progress display.
/// \author Martin Vala <mvala@cern.ch>
///
class NUtils : TObject {

  /// Constructor
  NUtils() {};
  /// Destructor
  virtual ~NUtils() {};

  public:
  /**
   * @brief Enable multi-threading with specified number of threads.
   * @param numthreads Number of threads to enable (0 for default).
   */
  static bool EnableMT(Int_t numthreads = -1);

  /**
   * @brief Disable ROOT's automatic object registration for the current process.
   *
   * This is useful when the application wants to avoid ROOT auto-registering
   * objects in directories and instead manage object lifetime explicitly.
   */
  static void DisableObjectAutoRegistration();

  /**
   * @brief Check if a path is accessible.
   * @param path Path to check.
   * @return True if accessible, false otherwise.
   */
  static bool AccessPathName(std::string path);

  /**
   * @brief Check whether a path is a split-output directory (a local directory with
   *        `manifest.json`).
   *
   * Remote URLs are never treated as split bases: the split output is written locally
   * (partials, locks, resume checks all use the local filesystem).
   *
   * @param path Path to check.
   * @return True when @p path is a local split-output directory.
   */
  static bool IsSplitBase(const std::string & path);

  /**
   * @brief Check if a file is supported.
   * @param filename Name of the file.
   * @return True if supported, false otherwise.
   */
  static bool IsFileSupported(std::string filename);

  /**
   * @brief Copy a file from source to destination.
   * @param source Source file path.
   * @param destination Destination file path.
   * @param progressbar If true, display a progress bar during copy (default: true).
   * @return Status code (0 for success).
   */
  static int Cp(std::string source, std::string destination, Bool_t progressbar = kTRUE);

  /**
   * @brief Remove a file or a whole directory tree, locally or on a storage element.
   *
   * One call for both worlds, because callers should not have to know where their data lives:
   *
   * - **Local paths** use `TSystem` (unlink, then a recursive walk for a directory).
   * - **`root://` (EOS/XRootD)** uses the server's own `mgm.cmd` interface, opened through
   *   `TFile::Open` with `filetype=raw` — the same mechanism `FindEos` uses for `find`. No `eos`/`xrdfs`
   *   binary is required, and no shell is involved.
   *
   * `xrdfs rm -r` is refused by some servers ("Removing relative path '-r' is disallowed"), so a remote
   * tree is walked and emptied bottom-up with `mgm.cmd=ls`, `mgm.cmd=rm` and `mgm.cmd=rmdir` instead.
   *
   * @param path The file or directory to remove; a URL or a local path.
   * @param recursive Descend into a directory. False refuses a non-empty directory rather than failing
   *        halfway through it.
   * @return True when everything named was removed (or was already gone).
   */
  static bool Rm(const std::string & path, bool recursive = false);

  /**
   * @brief A monotonic timestamp in seconds, for timing a phase.
   *
   * `steady_clock`, so it cannot jump when the system time is adjusted — which is what a duration needs.
   * Only differences between two readings are meaningful; the origin is arbitrary.
   *
   * @return Seconds since an unspecified origin.
   */
  static double Now();

  /**
   * @brief The elapsed seconds between two `Now()` readings.
   * @param since A value previously returned by `Now()`.
   * @return Seconds elapsed since then; 0 when `since` is not positive.
   */
  static double Since(double since);

  static bool CreateDirectory(const std::string & path);
  /**
   * @brief Parse a boolean-like environment value string.
   *
   * Accepts `1`, `true`, `yes`, `on` (case-insensitive) as true.
   */
  static bool ParseBoolEnv(const char * value);

  /**
   * @brief Open a ROOT file.
   * @param filename File name.
   * @param mode File open mode ("READ", "UPDATE", etc.).
   * @param createLocalDir Create local directory if needed.
   * @return Pointer to opened TFile.
   */
  static TFile * OpenFile(std::string filename, std::string mode = "READ", bool createLocalDir = true);

  /**
   * @brief Open a raw file and return its content as string.
   * @param filename File name.
    * @param chunkSize Read chunk size in bytes (default 4096).
   * @return File content.
   */
    static std::string OpenRawFile(std::string filename, Int_t chunkSize = 4096);

  /**
   * @brief Save content to a raw file.
   * @param filename File name.
   * @param content Content to save.
   * @return True if successful.
   */
  static bool SaveRawFile(std::string filename, std::string content);

  /**
   * @brief Open a macro file.
   * @param filename Macro file name.
   * @return Pointer to TMacro object.
   */
  static TMacro * OpenMacro(std::string filename);

  /**
   * @brief The current precompiled library for a macro, when one was built for it.
   *
   * A precompiled library is produced at image build time by `scripts/precompile-macros.sh` and
   * recorded in `<macro-dir>/.precompiled/<root-version>/precompiled.json`. This returns the library
   * only while a manifest matches the running ROOT and the macro's size and mtime; a changed macro,
   * a different ROOT, or a missing manifest answers an empty string, so the caller interprets the
   * macro instead. Remote macros never have a cache.
   *
   * @param filename Macro file name (may contain environment variables).
   * @param entry Receives the entry function recorded for the library.
   * @param sourceRoot Receives the directory the library was compiled from; its ACLiC dictionary
   *        refers to the macro by that relative path, so the caller loads it from there.
   * @param kind Receives how the library was built, which decides how to load it: `"plain"` for a
   *        library compiled with the compiler directly, `"aclic"` for one ACLiC produced (the
   *        dictionary in an ACLiC library makes ROOT re-parse the macro's source on every load, which
   *        costs seconds; a plain one loads in milliseconds).
   * @return Absolute library path, or an empty string when there is no usable cache.
   */
  static std::string PrecompiledMacro(const std::string & filename, std::string & entry,
                                      std::string * sourceRoot = nullptr, std::string * kind = nullptr);

  /**
   * @brief Run a macro, from its precompiled library when one is current, else interpreted.
   *
   * Loading a library and calling its entry does not execute the macro's source through cling, which
   * is what makes a room start faster. Macros with arguments, user macros, remote macros and stale
   * caches fall back to OpenMacro()/TMacro::Exec(), exactly as before. Set
   * `NDMSPC_MACRO_PRECOMPILED=0` to force the interpreted path.
   *
   * @param filename Macro file name.
   * @return True when the macro was executed (either way), false when it could not be opened.
   */
  static bool ExecMacro(const std::string & filename);

  /**
   * @brief Whether the last {@link ExecMacro} ran from a precompiled library rather than interpreted.
   *
   * An accessor rather than an extra parameter because the signature is shared with every caller
   * (`ndmspc-run`, `ndmspc-worker`, the test harness), and a caller that wants to report which path
   * a macro took is the one place that asks. False before the first call.
   */
  static bool LastMacroLoadWasPrecompiled();

  /**
   * @brief Which path the last {@link ExecMacro} took: `"plain"`, `"aclic"` or `"interpreted"`.
   *
   * The three costs differ by orders of magnitude (milliseconds, seconds, seconds), so a caller that
   * reports a load is worth telling which one it was rather than a bare yes/no. `"none"` before the
   * first call.
   */
  static std::string LastMacroLoadPath();

  /**
   * @brief Build a macro's plain library if it is missing or stale, so the next load is fast.
   *
   * A server calls this for the macros it was given at start (`-m`), so the first use of a tool does
   * not pay for the compile. Driven through CMake (`find_package(ROOT)` and an `add_library`), never a
   * hand-written compiler command line, so the platform's shared-library conventions are CMake's.
   *
   * Best effort by design: a runtime image has no compiler, and a macro may not compile at all. The
   * caller is told what happened and the macro is interpreted otherwise — a server must not fail to
   * start over it.
   *
   * @param filename Macro file name (local; a remote macro has nowhere to be built).
   * @param force    Build even when a current library already exists.
   * @return The library path, or "" when nothing was built.
   */
  static std::string BuildMacroLibrary(const std::string & filename, bool force = false);

  /**
   * @brief Loads a JSON configuration file into the provided json object.
   *
   * @param cfg Reference to a json object where the file contents will be loaded.
   * @param filename Path to the JSON file to load.
   * @return true if the file was loaded and parsed successfully, false otherwise.
   */
  static bool LoadJsonFile(json & cfg, std::string filename);

  /**
   * @brief Load a JSON file, resolving a relative path against a base directory.
   *
   * The path is expanded ('~' and environment variables) and tried as given; when it does not
   * exist, `<baseDir>/<path>` is tried next. This is the "relative to the macro directory" lookup
   * the merging macros use; the file is merged over whatever @p cfg already holds (the defaults).
   *
   * @param cfg      json object the file is merged into.
   * @param filename Path of the JSON file (may be relative).
   * @param baseDir  Fallback directory (e.g. the macro directory); may be empty.
   * @return true when the file was found and parsed.
   */
  static bool LoadJsonFileRelative(json & cfg, const std::string & filename, const std::string & baseDir);

  /**
   * @brief Directory of the macro being executed, so its sibling files can be found.
   *
   * ROOT's interpreter names the processed file for a direct `root file.C` run. `ndmspc-run`
   * executes macros through `TMacro::Exec`, where that name is null, so its exported macro list
   * (`NDMSPC_MACRO`) supplies the directory there.
   *
   * @return The macro's directory, or an empty string when it cannot be determined.
   */
  static std::string CurrentMacroDirectory();

  /**
   * @brief Installed data root, the directory holding macros/, tools/, tutorials/ and scripts/.
   *
   * This is the share directory (`<prefix>/share/ndmspc`), not the install prefix. Resolved in order:
   * `$NDMSPC_ROOT`, `$NDMSPC__HOME`, `$NDMSPC_DIR/share/ndmspc`, then `/usr/share/ndmspc`. Using one
   * helper keeps every CLI (server, mcp, run, cli) and the MCP tool catalog looking in the same place.
   *
   * @return The data root; never empty.
   */
  static std::string NdmspcRoot();

  /**
   * @brief The per-user directory this installation writes to: generated files, not shipped ones.
   *
   * Runtime state - the compiled tool libraries, the tool catalog, anything a running server produces -
   * belongs here rather than in the data root, which may be read-only (an installed image, a shared
   * `/usr`) and which holds what the installation ships. Resolved in order: `$NDMSPC_USER_DIR`,
   * `$XDG_DATA_HOME/ndmspc`, `$HOME/.local/share/ndmspc`, then `/tmp/ndmspc-<uid>` as a last resort for
   * an environment with no `HOME` (a minimal container) - a place that is at least writable.
   *
   * Subdirectories carry the running ROOT's version when what they hold depends on it
   * (see {@link ToolCacheDir}).
   *
   * @return The user directory; never empty.
   */
  static std::string NdmspcUserDir();

  /**
   * @brief Where a server keeps its compiled tool libraries and tool catalog for this ROOT.
   *
   * `<NDMSPC_USER_DIR>/tools/<gROOT->GetVersionInt()>`. A compiled library is tied to the ROOT it was
   * built against, so the version is part of the path and a ROOT upgrade simply starts a fresh one.
   * The directory is created on demand and is not required to exist beforehand.
   *
   * @return The cache directory; never empty.
   */
  static std::string ToolCacheDir();

  /**
   * @brief Type describing raw JSON injections.
   *
   * Each entry is a pair where the first element is a vector of nested keys
   * representing the path inside a JSON object, and the second element is
   * the raw JSON string to inject at that path.
   */
  using RawJsonInjections = std::vector<std::pair<std::vector<std::string>, std::string>>;

  /**
   * Injects multiple raw JSON strings into a json object at the specified
   * nested key paths. Each entry in the injections vector is a pair of:
   *   - keys:    nested key path (e.g. {"data", "detector", "list"})
   *   - rawJson: raw JSON string to inject at that path
   *
   * This avoids re-parsing raw JSON strings, preserving the exact output of TBufferJSON.
   *
  * @param j          The json object to inject into
  * @param injections Vector of {keys, rawJson} pairs
   * @return           The final JSON string with all raw JSONs injected
   * @throws std::invalid_argument if any keys array is empty
   * @throws std::runtime_error if any placeholder is not found after dump
   */
  static std::string InjectRawJson(json & j, const RawJsonInjections & injections);

  /**
   * @brief Add one raw JSON injection entry into metadata field.
   *
   * The server serializer can later collect these entries and apply InjectRawJson
   * without each handler duplicating metadata format details.
   *
   * @param j JSON envelope that stores injection metadata
   * @param path Nested key path where raw JSON should be injected
   * @param rawJson Raw JSON string to inject
   * @param injectionsKey Metadata key used to store injection entries
   */
  static void AddRawJsonInjection(json & j, const std::vector<std::string> & path, const std::string & rawJson,
                                  const std::string & injectionsKey = "__raw_json_injections");

  /**
   * @brief Collect raw JSON injection entries from metadata field.
   *
   * @param j JSON envelope containing injection metadata
   * @param injections Output vector of parsed {path, rawJson} entries
   * @param injectionsKey Metadata key used to store injection entries
   * @return True if metadata exists and at least one valid injection was collected
   */
  static bool CollectRawJsonInjections(const json & j, RawJsonInjections & injections,
                                       const std::string & injectionsKey = "__raw_json_injections");

  /**
   * @brief Merge raw JSON string with metadata fields.
   *
   * Parses the raw JSON string and merges in metadata fields. Metadata fields
   * at the top level are added/merged directly; nested paths are not supported.
   *
   * @param rawJson Raw JSON string to merge into
   * @param metadata JSON object with fields to merge
   * @return Merged JSON string
   */
  static std::string MergeRawJsonWithMetadata(const std::string & rawJson, const json & metadata);

  /**
   * @brief Project a THnSparse histogram onto specified axes.
   * @param hns Input THnSparse.
   * @param axes Axes to project.
   * @param option Projection options.
   * @return Pointer to projected TH1.
   */
  static TH1 * ProjectTHnSparse(THnSparse * hns, const std::vector<int> & axes, Option_t * option = "");

  /**
   * @brief Set axis ranges for THnSparse using vector of ranges.
   * @param sparse Input THnSparse.
   * @param ranges Vector of axis ranges.
   * @param withOverflow Include overflow bins.
   * @param modifyTitle Modify histogram title.
   * @param reset Reset axis ranges before setting new ones.
   * @return True if successful.
   */
  static bool SetAxisRanges(THnSparse * sparse, std::vector<std::vector<int>> ranges = {}, bool withOverflow = false,
                            bool modifyTitle = false, bool reset = true);

  /**
   * @brief Set axis ranges for THnSparse using map of ranges.
   * @param sparse Input THnSparse.
   * @param ranges Map of axis ranges.
   * @param withOverflow Include overflow bins.
   * @param modifyTitle Modify histogram title.
   * @param reset Reset axis ranges before setting new ones.
   * @return True if successful.
   */
  static bool SetAxisRanges(THnSparse * sparse, std::map<int, std::vector<int>> ranges, bool withOverflow = false,
                            bool modifyTitle = false, bool reset = true);

  /**
   * @brief Get axis range in base for rebinned axis.
   * @param a Axis pointer.
   * @param rebin Rebin factor.
   * @param rebin_start Start bin for rebinning.
   * @param bin Bin index.
   * @param min Output minimum bin.
   * @param max Output maximum bin.
   * @return True if successful.
   */
  static bool GetAxisRangeInBase(TAxis * a, int rebin, int rebin_start, int bin, int & min, int & max);

  /**
   * @brief Get axis range in base axis.
   * @param a Axis pointer.
   * @param min Minimum bin.
   * @param max Maximum bin.
   * @param base Base axis pointer.
   * @param minBase Output minimum base bin.
   * @param maxBase Output maximum base bin.
   * @return True if successful.
   */
  static bool GetAxisRangeInBase(TAxis * a, int min, int max, TAxis * base, int & minBase, int & maxBase);

  /**
   * @brief Create a TAxis from a list of labels.
   * @param name Axis name.
   * @param title Axis title.
   * @param labels Vector of labels.
   * @return Pointer to created TAxis.
   */
  static TAxis * CreateAxisFromLabels(const std::string & name, const std::string & title,
                                      const std::vector<std::string> & labels);

  /**
   * @brief Create a TAxis from a set of labels.
   * @param name Axis name.
   * @param title Axis title.
   * @param labels Set of labels.
   * @return Pointer to created TAxis.
   */
  static TAxis * CreateAxisFromLabelsSet(const std::string & name, const std::string & title,
                                         const std::set<std::string> & labels);

  /// Return the chunk labels (e.g. "0_1") whose ranges overlap the requested box.
  ///
  /// \param h          Any histogram carrying the original axes (e.g. a chunk file's object).
  /// \param chunkAxes  The `chunks.axes` spec from the split manifest / merge sidecar. Accepted
  ///                   forms: `[{"axis":0,"bins":4}]` (equal ranges), `[{"axis":0,
  ///                   "bins":["25_1_1","25_1_2"]}]` (explicit descriptors) or
  ///                   `[{"axis":0,"rebin":25,"start":1,"ids":[1,2]}]` or
  ///                   `[{"axis":0,"groups":[{"rebin":10,"start":1,"ids":[1]}, ...]}]`. A chunk
  ///                   label is the bin's ordinal in the axis definition (1..K), in spec order
  ///                   (`1_2`); `CreateChunkBinning` gives the `<rebin>_<start>_<id>` descriptors.
  /// \param box        Requested `[lo, hi]` per chunk axis, in spec order. Missing entries mean
  ///                   the full axis range; `lo > hi` yields no chunks.
  ///
  /// Range edges are inclusive on the upper side (ROOT's FindBin convention), so a request ending
  /// exactly on a chunk boundary also selects the next chunk (conservative, never misses data).
  static std::vector<std::string> FindChunks(THnBase * h, const json & chunkAxes,
                                             const std::vector<std::pair<double, double>> & box = {});

  /// Same, taking the manifest object entry (`objectEntry["chunks"]["axes"]`). Returns an empty
  /// vector when the object has no chunks.
  static std::vector<std::string> FindChunks(const json & objectEntry, THnBase * h,
                                             const std::vector<std::pair<double, double>> & box = {});

  /// Build the chunk bin labels (`<rebin>_<start>_<id>`) for one axis from a binning
  /// specification — the same way a binning definition is created, but **without** creating or
  /// filling the mapping histogram. Accepted specs:
  ///   `{"bins": K}`                        K equal ranges
  ///   `{"bins": [1, 26, 51, ...]}`         explicit 1-based bin edges (last = nbins+1)
  ///   `{"bins": ["25_1_1", ...]}`          explicit `{rebin, start, id}` descriptors
  ///   `{"widths": [[25, 4], ...]}`         width groups, as in a binning definition
  ///   `{"rebin": R, "start": S, "ids": [...]}` or `{"rebin": R, "start": S, "id": I}`
  /// Returns an empty vector when the spec is invalid or does not tile the axis.
  static std::vector<std::string> CreateChunkBinning(TAxis * axis, const json & spec);

  /**
   * @brief Convert TH1 to THnSparse.
   * @param h1 Input TH1.
   * @param names Axis names.
   * @param titles Axis titles.
   * @return Pointer to THnSparse.
   */
  static THnSparse * Convert(TH1 * h1, std::vector<std::string> names = {}, std::vector<std::string> titles = {});

  /**
   * @brief Convert TH2 to THnSparse.
   * @param h2 Input TH2.
   * @param names Axis names.
   * @param titles Axis titles.
   * @return Pointer to THnSparse.
   */
  static THnSparse * Convert(TH2 * h2, std::vector<std::string> names = {}, std::vector<std::string> titles = {});

  /**
   * @brief Convert TH3 to THnSparse.
   * @param h3 Input TH3.
   * @param names Axis names.
   * @param titles Axis titles.
   * @return Pointer to THnSparse.
   */
  static THnSparse * Convert(TH3 * h3, std::vector<std::string> names = {}, std::vector<std::string> titles = {});

  /**
   * @brief Reshape axes of THnSparse.
   * @param hns Input THnSparse.
   * @param order New axis order.
   * @param newAxes New axes (optional).
   * @param newPoint New point (optional).
   * @param option Option string.
   * @return Pointer to reshaped THnSparse.
   */
  static THnSparse * ReshapeSparseAxes(THnSparse * hns, std::vector<int> order, std::vector<TAxis *> newAxes = {},
                                       std::vector<int> newPoint = {}, Option_t * option = "E");

  /**
   * @brief Get minimum and maximum value of histogram bins.
   * @param h Input histogram.
   * @param min_val Output minimum value.
   * @param max_val Output maximum value.
   * @param include_overflow_underflow Include overflow/underflow bins.
   */
  static void GetTrueHistogramMinMax(const TH1 * h, double & min_val, double & max_val,
                                     bool include_overflow_underflow = false);

  /**
   * @brief Creates an array of axes objects from files in specified directories.
   *
   * Searches the given directories for files matching the specified file name and headers,
   * and constructs a TObjArray of axes objects found in those files.
   *
   * @param paths A vector of directory paths to search.
   * @param findPath The subdirectory path to look for within each directory.
   * @param fileName The name of the file to search for in each directory.
   * @param axesNames A vector of axis names
   * @param filterAxes Optional map of axis names to allowed value lists for filtering (default: empty).
   * @return A pointer to a TObjArray containing the axes objects, or nullptr if none found.
   */
  static TObjArray * AxesFromDirectory(const std::vector<std::string> paths, const std::string & findPath,
                                       const std::string & fileName, const std::vector<std::string> & axesNames, const std::map<std::string,std::vector<std::string>> & filterAxes = {});

  /**
   * @brief The directory labels each path names, in `axesNames` order.
   *
   * The relative-path cleanup `AxesFromDirectory` does (strip `findPath`, strip `fileName`,
   * collapse `//`, drop leading/trailing `/`) then split on `/`, so the two agree on what a path
   * says. A path whose token count differs from `axesNames.size()` is skipped, as
   * `AxesFromDirectory` skips it.
   *
   * @param paths A vector of file paths to read.
   * @param findPath The subdirectory path to strip from each.
   * @param fileName The file name to strip from each.
   * @param axesNames The axis each token belongs to, in order.
   * @return One label tuple per path.
   */
  static std::vector<std::vector<std::string>> LabelsFromDirectory(const std::vector<std::string> & paths,
                                                                  const std::string & findPath,
                                                                  const std::string & fileName,
                                                                  const std::vector<std::string> & axesNames);

  /**
   * @brief Tokenize a string by delimiter.
   * @param input Input string.
   * @param delim Delimiter character.
   * @return Vector of tokens.
   */
  static std::vector<std::string> Tokenize(std::string_view input, const char delim);

  /**
   * @brief Resolve a comma-separated macro list, so a bare name takes the directory of the entry
   *        before it.
   *
   * `"<dir>/one.C,two.C"` loads both from `<dir>`: an entry that names no directory of its own is
   * prefixed with the directory the entry before it named (a URL's directory included), so a list can
   * mix a directory's macros with paths elsewhere and remote URLs. An entry that names a directory is
   * used as it is and becomes the directory the bare names after it take. A list that begins with a
   * bare name falls back on @p defaultDir (the caller's macro directory); with that empty too the
   * name is left as it is.
   *
   * @param list Comma-separated macro paths, as given to `-m`.
   * @param defaultDir Directory for a bare name with nothing before it (default: none).
   * @return The macros, in order, each a path the server can open.
   */
  static std::vector<std::string> ResolveMacroList(std::string_view list, const std::string & defaultDir = "");

  /**
   * @brief Tokenize a string into integers by delimiter.
   * @param input Input string.
   * @param delim Delimiter character.
   * @return Vector of integers.
   */
  static std::vector<int> TokenizeInt(std::string_view input, const char delim);

  /**
   * @brief Join vector of strings into a single string with delimiter.
   * @param values Vector of strings.
   * @param delim Delimiter character.
   * @return Joined string.
   */
  static std::string Join(const std::vector<std::string> & values, const char delim = ',');

  /**
   * @brief Join vector of integers into a single string with delimiter.
   * @param values Vector of integers.
   * @param delim Delimiter character.
   * @return Joined string.
   */
  static std::string Join(const std::vector<int> & values, const char delim = ',');

  /**
   * @brief Find files in a path matching filename.
   * @param path Directory path.
   * @param filename Filename pattern.
   * @return Vector of found file paths.
   */
  static std::vector<std::string> Find(std::string path, std::string filename = "");

  /**
   * @brief Find local files in a path matching filename.
   * @param path Directory path.
   * @param filename Filename pattern.
   * @return Vector of found local file paths.
   */
  static std::vector<std::string> FindLocal(std::string path, std::string filename = "");

  /**
   * @brief Find EOS files in a path matching filename.
   * @param path Directory path.
   * @param filename Filename pattern.
   * @return Vector of found EOS file paths.
   */
  static std::vector<std::string> FindEos(std::string path, std::string filename = "");

  /**
   * @brief The paths an `eos find -f` listing names, as URLs under `host`.
   *
   * A symlink is listed as `<path> -> <target>`; its path is what was found, so a line is cut at that
   * ` -> ` and only its left side is kept.
   *
   * @param listing One path per line, as `eos find -f` prints it.
   * @param host The host the URLs are under (e.g. `eos.ndmspc.io`).
   * @return Vector of `root://<host>/<path>` URLs.
   */
  static std::vector<std::string> EosFindPaths(const std::string & listing, const std::string & host);

  /**
   * @brief Get unique values from vector of strings at specified axis.
   * @param paths Vector of paths.
   * @param axis Axis index.
   * @param path Path string.
   * @param token Token character.
   * @return Set of unique strings.
   */
  static std::set<std::string> Unique(std::vector<std::string> & paths, int axis, std::string path, char token = '/');

  /**
   * @brief Truncate vector of strings by a value.
   * @param values Vector of strings.
   * @param value Value to truncate by.
   * @return Truncated vector.
   */
  static std::vector<std::string> Truncate(std::vector<std::string> values, std::string value);

  /**
   * @brief Convert array to vector.
   * @param v1 Input array.
   * @param size Size of array.
   * @return Vector of integers.
   */
  static std::vector<int> ArrayToVector(Int_t * v1, int size);

  /**
   * @brief Convert vector to array.
   * @param v1 Input vector.
   * @param v2 Output array.
   */
  static void VectorToArray(std::vector<int> v1, Int_t * v2);

  /**
   * @brief Get string representation of coordinates.
   * @param coords Vector of coordinates.
   * @param index Index to highlight (-1 for none).
   * @param width Width for formatting.
   * @return String representation.
   */
  static std::string GetCoordsString(const std::vector<int> & coords, int index = -1, int width = 0);

  /**
   * @brief Get string representation of coordinates.
   * @param coords Vector of coordinates.
   * @param index Index to highlight (-1 for none).
   * @param width Width for formatting.
   * @return String representation.
   */
  static std::string GetCoordsString(const std::vector<size_t> & coords, int index = -1, int width = 0);

  /**
   * @brief Get string representation of coordinates (Long64_t).
   * @param coords Vector of coordinates.
   * @param index Index to highlight (-1 for none).
   * @param width Width for formatting.
   * @return String representation.
   */
  static std::string GetCoordsString(const std::vector<Long64_t> & coords, int index = -1, int width = 0);

  /**
   * @brief Get string representation of coordinates (string).
   * @param coords Vector of coordinates.
   * @param index Index to highlight (-1 for none).
   * @param width Width for formatting.
   * @return String representation.
   */
  static std::string GetCoordsString(const std::vector<std::string> & coords, int index = -1, int width = 0);

  /**
   * @brief Print coordinates safely.
   * @param coords Vector of coordinates.
   * @param index Index to highlight (-1 for none).
   */
  static void PrintPointSafe(const std::vector<int> & coords, int index = -1);

  /**
   * @brief Generate all permutations of a vector.
   * @param v Input vector.
   * @return Vector of permutations.
   */
  static std::vector<std::vector<int>> Permutations(const std::vector<int> & v);

  /**
   * @brief Get JSON value as string.
   * @param j Input JSON.
   * @return String value.
   */
  static std::string GetJsonString(json j);

  /**
   * @brief Get JSON value as integer.
   * @param j Input JSON.
   * @return Integer value.
   */
  static int GetJsonInt(json j);

  /**
   * @brief Get JSON value as double.
   * @param j Input JSON.
   * @return Double value.
   */
  static double GetJsonDouble(json j);

  /**
   * @brief Get process CPU and RSS memory statistics using ROOT's gSystem::GetProcInfo
   * @return json object containing cpu and rss information
   */
  static json GetSystemStats();

  /**
   * @brief How many CPUs this process may actually use.
   *
   * Inside a container `std::thread::hardware_concurrency()` answers for the *node*, which is not what
   * the process may use: a room limited to 250m runs on a machine with 64 cores and may use a quarter
   * of one, and every percentage computed against the node's count is then wrong. The cgroup is what
   * the kernel enforces, so that is what this reports - fractional when the limit asks for less than a
   * whole core - and the node's count only when nothing limits it.
   *
   * @param cgroupRoot Where the cgroup hierarchy is mounted; a parameter so the rule can be tested
   *                   against fixtures rather than whatever machine the test runs on.
   * @return The CPUs available, per the quota or the period that is in force (never 0).
   */
  static double AvailableCpuCount(const std::string & cgroupRoot = "/sys/fs/cgroup");

  /**
   * @brief How much memory this process may use, in kB.
   *
   * The memory twin of {@link AvailableCpuCount}: inside a container the machine's memory is not the
   * process's ceiling - a room limited to 1 GiB runs on a node with many - and the cgroup is what the
   * kernel enforces, so that is what this reports. A cgroup that limits nothing answers 0, which a
   * caller reads as "no known maximum"; the node's own memory is what it may then reach, and is the
   * fallback.
   *
   * @param cgroupRoot Where the cgroup hierarchy is mounted.
   * @param memInfoPath Where to read the node's memory total from when nothing limits the process.
   *        Ignored on macOS, which has no /proc: hw.memsize is read instead.
   * @return The ceiling in kB, or 0 when nothing says.
   */
  static long AvailableMemoryKb(const std::string & cgroupRoot = "/sys/fs/cgroup",
                                const std::string & memInfoPath = "/proc/meminfo");

  /**
   * @brief Get TFile read/write statistics by inspecting ROOT's list of open files
   * @return json object containing per-file and aggregated IO statistics
   */
  static json GetTFileIOStats();

  /**
   * @brief Get system-wide network interface totals (RX/TX bytes) in a cross-platform way.
   *        On Linux reads /proc/net/dev; on macOS uses the 64-bit counters from
   *        sysctl(NET_RT_IFLIST2) (`struct if_data64`), because the getifaddrs() if_data
   *        counters are 32-bit and wrap at 4 GiB.
   * @return json object containing per-interface and aggregated rx/tx bytes
   */
  static json GetNetDevStats();

  /**
   * @brief Get JSON value as boolean.
   * @param j Input JSON.
   * @return Boolean value.
   */
  static bool GetJsonBool(json j);

  /**
   * @brief Get JSON value as array of strings.
   * @param j Input JSON.
   * @return Vector of strings.
   */
  static std::vector<std::string> GetJsonStringArray(json j);

  /**
   * @brief Format time in seconds to human-readable string.
   * @param seconds Time in seconds.
   * @return Formatted time string.
   */
  static std::string FormatTime(long long seconds);

  /**
   * @brief Format byte size to human-readable binary units (B, KiB, MiB, ...).
   * @param bytes Size in bytes.
   * @param precision Decimal precision for units above bytes.
   * @return Formatted byte size string.
   */
  static std::string FormatBytes(long long bytes, int precision = 1);

  /**
   * @brief Display progress bar.
   * @param current Current progress.
   * @param total Total value.
   * @param barWidth Width of the bar.
   * @param prefix Prefix string.
   * @param suffix Suffix string.
   */
  static void ProgressBar(int current, int total, std::string prefix = "", std::string suffix = "", int barWidth = 50);

  /**
   * @brief Display progress bar with timing.
   * @param current Current progress.
   * @param total Total value.
   * @param startTime Start time point.
   * @param barWidth Width of the bar.
   * @param prefix Prefix string.
   * @param suffix Suffix string.
   */
  static void ProgressBar(int current, int total, std::chrono::high_resolution_clock::time_point startTime,
                          std::string prefix = "", std::string suffix = "", int barWidth = 50);

  /**
   * @brief Whether a progress bar has been written and its line not yet closed.
   *
   * A bar is drawn with a carriage return and no newline, so whatever prints next lands on top of it.
   * Anything that writes a line while a bar is up calls `EndProgressLine()` first; this says whether
   * that is needed.
   *
   * @return True when a bar is on the current line.
   */
  static bool IsProgressLineOpen();

  /**
   * @brief Close the line a progress bar was drawn on, if any, so the next output starts afresh.
   *
   * Writes the newline the bar withheld. Does nothing when no bar is open, so it is safe to call before
   * every line of output.
   */
  static void EndProgressLine();

  /**
   * @brief Create a ROOT TCanvas with specified name, title, and dimensions.
   *
   * This utility function creates and returns a pointer to a new TCanvas object.
   *
   * @param name Name of the canvas.
   * @param title Title of the canvas.
   * @param width Width of the canvas in pixels (default: 800).
   * @param height Height of the canvas in pixels (default: 600).
   * @return Pointer to the created TCanvas object.
   */
  static TCanvas * CreateCanvas(const std::string & name, const std::string & title, int width = 800, int height = 600);

  /**
   * @brief Safely delete a vector of ROOT objects, bypassing GarbageCollect.
   *
   * Extracts and empties pad primitive lists (to prevent GarbageCollect during
   * canvas/pad destruction), then deletes all objects directly.
   *
   * @param objects Vector of object pointers. Cleared after deletion.
   */
  static void SafeDeleteObjects(std::vector<TObject *> & objects);

  /**
   * @brief Safely delete a TList and all its contents, bypassing ROOT's GarbageCollect.
   *
   * Extracts objects into a vector, destroys the TList shell, then delegates
   * to SafeDeleteObjects.
   *
   * @param lst Pointer reference to the TList. Set to nullptr after deletion.
   */
  static void SafeDeleteTList(TList *& lst);

  /**
   * @brief Safely delete a TObject, handling TList contents and TCanvas/TPad cleanup.
   *
   * If the object is a TList, delegates to SafeDeleteTList. Otherwise deletes directly.
   *
   * @param obj Pointer reference to the object. Set to nullptr after deletion.
   */
  static void SafeDeleteObject(TObject *& obj);

  /**
   * @brief Build a 1D NGnTree from a list of ROOT files and the objects they hold.
   *
   * Creates a 1D NGnTree whose categorical axis carries the input file names as bin labels and
   * runs a process that opens each file and writes the selected objects as one branch per object
   * (one entry per file). The resulting file is the input of NGnTreeMerge().
   *
   * @param cfg        Configuration object (files[], objects[], outFile); the defaults are
   *                   NFileToNGnTreeDefaults.
   * @param outFile    Output file; overrides the configuration's 'outFile' when non-empty.
   * @param filesTxt   Optional text file with one input file path per line, overriding 'files'.
   * @param objectsCsv Optional comma-separated object list appended to 'objects'.
   * @param macroDir   Directory used as a fallback when resolving relative paths.
   * @return true when the processing completed successfully.
   */
  static bool FileToNGnTree(const json & cfg = NFileToNGnTreeDefaults, const std::string & outFile = "",
                            const std::string & filesTxt = "", const std::string & objectsCsv = "",
                            const std::string & macroDir = "");

  /**
   * @brief Merge the objects of an NGnTree file across all of its entries.
   *
   * Uses one NGnTree process whose axis is the object names: each bin merges one object and
   * writes its partial file (`<outFile>.<object>.root`, restoring the source directory layout),
   * and the partials are combined into `<outFile>` at the end. Bins run in parallel when the
   * configuration or the NDMSPC_* environment asks for several processes.
   *
   * @param cfg            Configuration object (inputFile, outFile, objects[], mergeTypes[],
   *                       onUnsupported, force, combine, processes, mode, port); the defaults are
   *                       NGnTreeMergeDefaults.
   * @param outFile        Base name for the partials and the combined file; overrides 'outFile'.
   * @param objectsCsv     Optional comma-separated object list appended to 'objects'.
   * @param deletePartials Remove the requested objects' partials (and the combined file) first.
   * @param macroDir       Directory used as a fallback when resolving relative paths.
   * @return true when the processing completed successfully.
   */
  static bool NGnTreeMerge(const json & cfg = NGnTreeMergeDefaults, const std::string & outFile = "",
                           const std::string & objectsCsv = "", bool deletePartials = false,
                           const std::string & macroDir = "");

  /**
   * @brief Build an NGnTree from selected THnSparse objects, with several binnings, and project
   *        each object to one chosen observable axis per bin.
   *
   * Input is either a ROOT file (objects at `<objectDirectory>/<name>`) or a split base
   * (a directory with `manifest.json`): in the latter case each object's chunks and per-input
   * files are added into one in-memory object, cached per worker.
   *
   * The NGnTree axes are clones of the requested source axes (renamed), several binning
   * definitions are added from `binnings`, and the process function sets the bin's axis ranges,
   * projects every object (`THnSparse::Projection`) and stores its entries as a parameter.
   *
   * @param cfg      Configuration (see NGnTreeBinningDefaults).
   * @param macroDir Directory used as a fallback when resolving relative paths.
   * @return true when the processing completed successfully.
   */
  static bool NGnTreeBinning(const json & cfg = NGnTreeBinningDefaults, const std::string & macroDir = "");

  /// \cond CLASSIMP
  ClassDef(NUtils, 0);
  /// \endcond;

}; // namespace NUtils
} // namespace Ndmspc
#endif
