#include <string>
#include <ndmspc/core/NLogger.h>
#include <ndmspc/core/NUtils.h>
#include <ndmspc/hep/NAnalysisUtils.h>

void NParamsSystematics(const std::string & cfgFile = "")
{
  ///
  /// Process the systematics of an imported parameters tree
  ///
  /// The configuration names the input tree, the output tree, the parameters to accumulate, the
  /// reference bin of every axis and the variation groups (`sys`): each group names the axes that
  /// vary together. `Ndmspc::NAnalysisUtils::ProcessSystematics` does the work; this macro only
  /// finds the configuration, so the same call serves a plain `root` run and `ndmspc-run`.
  ///
  /// `cfgFile` is the whole configuration; when empty, the `sys_multi.json` next to this macro is
  /// used — the systematics of `PAR_ngnt_multi.root`, the tree `NParamsImportMulti.C` combines.
  /// A relative path is resolved against the run location and then against the macro directory.
  ///
  /// root -l -b -q 'macros/examples/import/NParamsSystematics.C'
  /// ndmspc-run -n 22:1 macros/examples/import/NParamsSystematics.C
  ///

  const std::string macroDir = Ndmspc::NUtils::CurrentMacroDirectory();

  std::string cfg = cfgFile;
  if (cfg.empty()) {
    cfg = macroDir.empty() ? "sys_multi.json" : macroDir + "/sys_multi.json";
  }
  else if (!macroDir.empty() && !Ndmspc::NUtils::AccessPathName(cfg)) {
    const std::string relative = macroDir + "/" + cfgFile;
    if (Ndmspc::NUtils::AccessPathName(relative)) cfg = relative;
  }

  if (!Ndmspc::NUtils::AccessPathName(cfg)) {
    NLogError("NParamsSystematics: Cannot find configuration '%s' !!!", cfg.c_str());
    return;
  }

  NLogInfo("NParamsSystematics: Processing systematics with '%s' ...", cfg.c_str());
  Ndmspc::NAnalysisUtils::ProcessSystematics(cfg);
}
