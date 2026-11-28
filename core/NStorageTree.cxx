#include <TSystem.h>
#include <TROOT.h>
#include <TFolder.h>
#include <TDirectory.h>
#include <chrono>
#include "NBinning.h"
#include "NBinningDef.h"
#include "NBinningPoint.h"
#include "NLogger.h"
#include "NUtils.h"

#include "NStorageTree.h"

/// \cond CLASSIMP
ClassImp(Ndmspc::NStorageTree);
/// \endcond

namespace Ndmspc {
NStorageTree::NStorageTree(NBinning * binning) : TObject(), fBinning(binning), fParameterRanges(new NParameterRanges())
{
  ///
  /// Constructor
  ///
  // InitTree("/tmp/ngnt.root", "ngnt");
}
NStorageTree::~NStorageTree()
{
  ///
  /// Destructor
  ///
  // Only free the ranges when this object owns them. When they came from a file's user info that list
  // owns them and frees them with the tree, so touching them here would be a double free.
  if (fOwnsParameterRanges) SafeDelete(fParameterRanges);
  fParameterRanges = nullptr;
}

void NStorageTree::Clear(Option_t * option)
{
  ///
  /// Clear object
  ///
  TString opt(option);
  opt.ToUpper();

  if (opt.Contains("F")) {
    if (fFile) {
      fFile->Close();
      delete fFile;
      fFile = nullptr;
    }
    fTree = nullptr;
    // The tree (and with it any ranges object in its user info) is gone. Recreate an owned, empty one
    // rather than leaving a dangling pointer behind.
    if (!fOwnsParameterRanges) {
      fParameterRanges     = new NParameterRanges();
      fOwnsParameterRanges = kTRUE;
    }
    else if (fParameterRanges) {
      fParameterRanges->ClearRanges();
    }
  }
  fBranchesMap.clear();
  fFileName = "ngnt.root";
  fPrefix.clear();
  fPostfix.clear();
}

void NStorageTree::Print(Option_t * option) const
{
  ///
  /// Print object
  ///

  TString opt(option);
  opt.ToUpper();

  NLogInfo("TTree:");
  NLogInfo("  filename='%s'", fFileName.c_str());
  NLogInfo("  tree name='%s' entries=%lld address=%p", fTree ? fTree->GetName() : "n/a",
           fTree ? fTree->GetEntries() : -1, fTree);
  NLogInfo("  tree entries=%lld", fTree ? fTree->GetEntries() : -1);
  NLogInfo("  prefix='%s'", fPrefix.c_str());
  NLogInfo("  postfix='%s'", fPostfix.c_str());
  std::string branchNames = NUtils::GetCoordsString(GetBrancheNames());
  NLogInfo("  branches: size=%d %s", fBranchesMap.size(), branchNames.c_str());

  if (opt.Contains("A")) {
    for (auto & kv : fBranchesMap) {
      kv.second.Print();
    }
  }
  else {
  }
}
bool NStorageTree::InitTree(const std::string & filename, const std::string & treename)
{
  ///
  /// Init tree
  ///

  // Set filename
  if (!filename.empty()) {
    fFileName = gSystem->ExpandPathName(filename.c_str());
  }
  else {
    // NLogWarning("NStorageTree::InitTree: File was not defined, using RAM memory as storage ...",
    //                  fFileName.c_str());
    fFileName = "";
    gROOT->cd();
  }

  NLogTrace("Initializing tree '%s' using filename '%s' ...", treename.c_str(), fFileName.c_str());

  if (!fFileName.empty()) {
    // Open file
    fFile = NUtils::OpenFile(fFileName.c_str(), "RECREATE");
    if (!fFile) {
      NLogError("NStorageTree::InitTree: Cannot open file '%s' !!!", fFileName.c_str());
      return false;
    }
    if (fPrefix.empty()) fPrefix = gSystem->GetDirName(fFileName.c_str());
    if (fPostfix.empty()) fPostfix = gSystem->BaseName(fFileName.c_str());
  }

  NLogTrace("NStorageTree::InitTree: Creating tree '%s' ...", treename.c_str());
  fTree = new TTree(treename.c_str(), "ngnt tree");
  if (!fTree) {
    NLogError("Cannot create tree '%s' using file '%s' !!!", treename.c_str(), fFileName.c_str());
    return false;
  }

  // Configure TTree IO / buffering from environment variables (tuned for large remote filesystems)
  // NDMSPC_TTREE_BASKET_SIZE: bytes per branch (default 1MB)
  // NDMSPC_TTREE_AUTOFLUSH: entries to flush (negative value means entries, default -100)
  // NDMSPC_TTREE_AUTOSAVE: autosave frequency (negative value means entries, default -500)
  const char * envBasket    = gSystem->Getenv("NDMSPC_TTREE_BASKET_SIZE");
  const char * envAutoFlush = gSystem->Getenv("NDMSPC_TTREE_AUTOFLUSH");
  const char * envAutoSave  = gSystem->Getenv("NDMSPC_TTREE_AUTOSAVE");

  // ROOT defaults
  Long64_t basketSize = 32000LL;      // 32 KB per branch (ROOT default)
  Long64_t autoFlush  = -30000000LL;  // 30 MB (ROOT default)
  Long64_t autoSave   = -300000000LL; // 300 MB (ROOT default)

  try {
    if (envBasket) basketSize = std::stoll(std::string(envBasket));
  }
  catch (...) {
    NLogWarning("NDMSPC_TTREE_BASKET_SIZE invalid: '%s'", envBasket ? envBasket : "(null)");
  }
  try {
    if (envAutoFlush) autoFlush = std::stoll(std::string(envAutoFlush));
  }
  catch (...) {
    NLogWarning("NDMSPC_TTREE_AUTOFLUSH invalid: '%s'", envAutoFlush ? envAutoFlush : "(null)");
  }
  try {
    if (envAutoSave) autoSave = std::stoll(std::string(envAutoSave));
  }
  catch (...) {
    NLogWarning("NDMSPC_TTREE_AUTOSAVE invalid: '%s'", envAutoSave ? envAutoSave : "(null)");
  }

  // Apply settings
  // SetBasketSize("*") requires existing branches; calling it on a fresh tree prints a ROOT error.
  if (basketSize > 0) {
    TObjArray * branches = fTree->GetListOfBranches();
    if (branches && branches->GetEntriesFast() > 0) {
      fTree->SetBasketSize("*", basketSize);
      NLogTrace("NStorageTree::InitTree: SetBasketSize(*, %lld)", (long long)basketSize);
    }
    else {
      NLogTrace("NStorageTree::InitTree: Skip SetBasketSize(*, %lld) (no branches yet)", (long long)basketSize);
    }
  }
  fTree->SetAutoFlush(autoFlush);
  NLogTrace("NStorageTree::InitTree: SetAutoFlush(%lld)", (long long)autoFlush);
  fTree->SetAutoSave(autoSave);
  NLogTrace("NStorageTree::InitTree: SetAutoSave(%lld)", (long long)autoSave);

  return true;
}
bool NStorageTree::SetFileTree(TFile * file, TTree * tree)
{
  ///
  /// Set File and tree
  ///
  if (!tree) {
    NLogError("NStorageTree::SetFileTree: tree is nullptr !!!");
    return false;
  }
  fFile = file;
  if (fFile) {
    NLogTrace("NStorageTree::SetFileTree: Setting file tree from file '%s' ...", fFile->GetName());
    // if (fPrefix.empty() || force) fPrefix = gSystem->GetDirName(fFile->GetName());
    // if (fPostfix.empty()) fPostfix = gSystem->BaseName(fFile->GetName());
    fPrefix   = gSystem->GetDirName(fFile->GetName());
    fPostfix  = gSystem->BaseName(fFile->GetName());
    fFileName = fFile->GetName();
  }
  fTree = tree;

  // The parameter ranges are written beside the tree (user info slot 2). A file written before they
  // were recorded simply has no such object, which leaves the ranges empty rather than failing.
  if (fTree->GetUserInfo()) {
    NParameterRanges * ranges = dynamic_cast<NParameterRanges *>(fTree->GetUserInfo()->At(2));
    if (ranges != nullptr && ranges != fParameterRanges) {
      // The user info list owns this object and frees it with the tree, so this instance must not.
      if (fOwnsParameterRanges) SafeDelete(fParameterRanges);
      fParameterRanges     = ranges;
      fOwnsParameterRanges = kFALSE;
    }
  }
  // print prefix and postfix
  return true;
}

Long64_t NStorageTree::GetEntry(Long64_t entry, NBinningPoint * point, bool checkBinningDef)
{
  ///
  /// Get entry
  ///

  NLogTrace("Getting entry=%lld nbranches=%d ...", entry, fBranchesMap.size());
  // fTree->Print();
  // Print warning if entry is out of bounds and return 0
  if (entry < 0 || entry >= fTree->GetEntries()) {
    NLogWarning("Entry %lld is out of bounds [0, %lld]. Reading 0 bytes and objects remain from last valid entry.",
                entry, fTree->GetEntries() - 1);
    fBinning->GetPoint()->Reset();
    return 0;
  }

  if (point) {
    if (!point->SetPointContentFromLinearIndex(entry, checkBinningDef)) {
      NLogError("NStorageTree::GetEntry: Cannot set point content from linear index %lld !!!", entry);
      return 0;
    }
  }
  else {
    NLogWarning("NStorageTree::GetEntry: Binning point is nullptr, cannot set point content !!!");
    return 0;
  }
  Long64_t bytessum = 0;

  for (auto & kv : fBranchesMap) {
    NLogTrace("NStorageTree::GetEntry: Getting content from '%s' branch ...", kv.first.c_str());
    if (kv.second.GetBranch() == nullptr) {
      NLogError("NStorageTree::GetEntry: Branch '%s' is not initialized !!!", kv.first.c_str());
      continue;
    }
    // check if branch is enabled
    if (kv.second.GetBranchStatus() == 0) {
      NLogTrace("NStorageTree::GetEntry: Branch '%s' is disabled !!! Skipping ...", kv.first.c_str());
      continue;
    }
    bytessum += kv.second.GetEntry(fTree, entry);
  }

  ProcInfo_t info;
  gSystem->GetProcInfo(&info);
  NLogDebug2("NStorageTree::GetEntry: [entry=%lld] Bytes read : %.3f MB [RSS]: %ld kB file='%s'", entry,
             (double)bytessum / (1024 * 1024), info.fMemResident, fFileName.empty() ? "memory" : fFileName.c_str());

  // NLogDebug("NStorageTree::GetEntry: [entry=%lld] Bytes read : %.3f MB  file='%s'", entry,
  //           (double)bytessum / (1024 * 1024), fFileName.empty() ? "memory" : fFileName.c_str());

  return bytessum;
}

Int_t NStorageTree::Fill(NBinningPoint * point, NStorageTree * hnstIn, bool ignoreFilledCheck,
                         std::vector<std::vector<int>> ranges, bool useProjection)
{
  ///
  /// Fill Entry
  ///
  NLogTrace("NStorageTree::Fill: Filling entry in NStorageTree ...");

  if (fTree == nullptr) {
    NLogError("NStorageTree::Fill: Tree is not initialized !!! Run 'NStorageTree::InitTree(...)' first !!!");
    return -2;
  }

  for (auto & kv : fBranchesMap) {
    NLogTrace("NStorageTree::Fill: Saving content from %s ...", kv.first.c_str());
    if (hnstIn) {
      THnSparse * in = (THnSparse *)hnstIn->GetBranch(kv.first)->GetObject();
      if (ranges.size() > 0) {
        NUtils::SetAxisRanges(in, ranges);
      }
      kv.second.Branch(fTree, nullptr);
      kv.second.SaveEntry(hnstIn->GetBranch(kv.first), useProjection);
    }
    else {
      kv.second.SaveEntry(GetBranch(kv.first), false);
    }
  }

  // Record what this point's parameters covered before the point is filled (filling resets them).
  RecordParameterRanges();

  Long64_t bin = point->Fill(ignoreFilledCheck);
  if (bin < 0 && ignoreFilledCheck == false) {
    // fBinning->GetDefinition()->GetContent()->SetBinContent(point->GetStorageCoords(), point->GetEntryNumber());

    NLogWarning("Point was already processed, skipping ...");
    // NLogWarning("NStorageTree::Fill: Point was already filled !!!");
    return -2;
  }

  // NLogInfo("NStorageTree::Fill: bin=%lld -> tree entries=%lld", bin, fTree->GetEntries());
  // if (bin > fTree->GetEntries()) {
  //   NLogError("NStorageTree::Fill: Filled bin %lld is greater than tree entries %lld !!!", bin,
  //                  fTree->GetEntries());
  //   return -2;
  // }

  if (fTree == nullptr) {
    NLogError("NStorageTree::Fill: Tree is not initialized !!!");
    return -2;
  }
  // Filling entry to tree
  Int_t nBytes = fTree->Fill();
  NLogTrace("NStorageTree::Fill: Filled entry %lld -> tree entries=%lld %d", bin, fTree->GetEntries(), nBytes);

  if (fFile && nBytes <= 0) {
    NLogError("NStorageTree::Fill: Failed to fill tree '%s' in file '%s' !!!", fTree->GetName(), fFile->GetName());
    return -3;
  }

  Long64_t entry = fTree->GetEntries() - 1;

  // point->Print();
  // Set bin content in the template histogram for the binning definition
  for (auto & defs : fBinning->GetDefinitions()) {
    if (defs.second->ContainsBin(point->GetCoords())) {
      defs.second->GetContent()->SetBinContent(point->GetStorageCoords(), point->GetEntryNumber());
      defs.second->GetIds().push_back(point->GetEntryNumber());
    }
  }
  // fBinning->GetDefinition()->GetContent()->SetBinContent(point->GetStorageCoords(), point->GetEntryNumber());
  point->SetEntryNumber(entry);

  ProcInfo_t info;
  gSystem->GetProcInfo(&info);
  NLogDebug2("NStorageTree::Fill: [entry=%lld] Bytes written : %.3f MB [RSS]: %ld kB file='%s'", entry,
             (Double_t)nBytes / (1024 * 1024), info.fMemResident,
             fTree->GetCurrentFile() ? fTree->GetCurrentFile()->GetName() : "memory");

  return nBytes;
}

void NStorageTree::RecordParameterRanges()
{
  ///
  /// Extend the recorded parameter ranges from the current point's parameters
  ///
  /// Runs for every filled entry, so the range is what the tree actually covered rather than a bound
  /// some config guessed. A parameter a point never filled is skipped: NParameters keeps a placeholder
  /// there, which would otherwise flatten the range to that placeholder.
  ///

  if (fParameterRanges == nullptr) return;

  NTreeBranch * b = GetBranch("_params");
  if (b == nullptr) return;

  NParameters * params = dynamic_cast<NParameters *>(b->GetObject());
  if (params == nullptr || params->GetHisto() == nullptr) return;

  TH1D *       histo = params->GetHisto();
  const Int_t  nbins = histo->GetNbinsX();
  const TAxis * axis = histo->GetXaxis();
  for (Int_t bin = 1; bin <= nbins; bin++) {
    const char * name = axis->GetBinLabel(bin);
    if (name == nullptr || *name == '\0') continue;

    const Double_t value = histo->GetBinContent(bin);
    if (!std::isfinite(value)) continue;

    fParameterRanges->Add(name, value);
  }
}

bool NStorageTree::Close(bool write, std::map<std::string, TList *> outputs)
{
  ///
  /// Close
  ///

  if (write) {

    if (!fTree) {
      // NLogError("NStorageTree::Close: Tree is not initialized !!!");
      return false;
    }

    TList * userInfo = fTree->GetUserInfo();
    if (fBinning) {
      userInfo->Add(fBinning->Clone());
    }
    else {
      NLogError("NStorageTree::Close: Binning is not present, cannot store binning in user info !!! "
                "Skipping to store tree content also ...");
      if (fFile) fFile->Close();
      return false;
    }
    userInfo->Add(Clone());

    // The parameter ranges sit beside the tree (user info slot 2) rather than inside NParameters, so a
    // reader of the parameters does not carry them along. Snapshot first: fParameterRanges may be the
    // very object an earlier read took from this same list.
    if (fParameterRanges) {
      NParameterRanges snapshot(*fParameterRanges);

      TObject * previous = userInfo->FindObject(snapshot.GetName());
      if (previous == nullptr) previous = userInfo->At(2);

      if (previous != nullptr) {
        userInfo->Remove(previous);
        if (previous == fParameterRanges) {
          // Detached from the list, so nobody else frees it: this instance keeps it from here on.
          fOwnsParameterRanges = kTRUE;
        }
        else {
          delete previous; // a stale copy from an earlier write of this tree
        }
      }

      if (snapshot.GetNParameters() > 0) userInfo->Add(new NParameterRanges(snapshot));
    }

    if (fFile) {
      fFile->cd();
      // fFile->Print();

      fFile->cd();
      fTree->Write("", TObject::kOverwrite);

      fFile->mkdir("outputs");
      fFile->cd("outputs");
      for (auto & kv : outputs) {
        if (kv.second && !kv.second->IsEmpty()) {

          kv.second->Write(kv.first.c_str(), TObject::kSingleKey);
          NLogTrace("NStorageTree::Close: Output list '%s' with %d objects was written", kv.first.c_str(),
                    kv.second->GetEntries());
        }
      }

      fFile->Close();
      NLogTrace("NStorageTree::Close: NGnTree was written to file '%s' ...", fFile->GetName());
    }
  }
  else {
    if (fFile) {
      // Remove 'this' from TTree's UserInfo before deleting the file.
      // TTree is owned by TFile; when SafeDelete(fFile) triggers ~TFile -> ~TTree,
      // TTree::GetUserInfo()->Delete() would free 'this' (self-deletion / UAF).
      // macOS's allocator catches this immediately; Linux silently corrupts memory.
      if (fTree && fTree->GetUserInfo()) {
        fTree->GetUserInfo()->Remove(this);
      }
      fFile->Close();
      NLogTrace("File '%s' was closed without saving ...", fFile->GetName());
    }
  }

  SafeDelete(fFile);
  // gROOT->GetListOfFiles()->Remove(fFile); // Remove file from ROOT file list to prevent it from being closed
  fFile = nullptr;
  fTree = nullptr;
  return true;
}

std::vector<std::string> NStorageTree::GetBrancheNames(bool onlyEnabled) const
{
  ///
  /// Get branch names
  ///
  std::vector<std::string> keys;
  for (auto & kv : fBranchesMap) {
    // TODO:: Checking if enabled
    if (kv.second.GetBranchStatus() == 0 && onlyEnabled) continue;
    keys.push_back(kv.first);
  }
  return keys;
}
bool NStorageTree::AddBranch(const std::string & name, void * address, const std::string & className)
{

  if (fBranchesMap.find(name) != fBranchesMap.end()) {
    NLogWarning("Branch '%s' already exists, returning existing branch ...", name.c_str());
    return fBranchesMap[name].GetBranch();
  }

  if (fTree == nullptr) {
    NLogError("Tree is not initialized !!! Run 'NGnTree::InitTree(...)' first !!!");
    return false;
  }

  fBranchesMap[name] = NTreeBranch(fTree, name, address, className);
  return true;
}
NTreeBranch * NStorageTree::GetBranch(const std::string & name)
{
  ///
  /// Return branch by name
  ///
  if (name.empty()) {
    NLogError("NStorageTree::GetBranch: Branch name is empty !!!");
    return nullptr;
  }

  if (fBranchesMap.find(name) == fBranchesMap.end()) {
    // NLogError("NStorageTree::GetBranch: Branch '%s' not found !!!", name.c_str());
    return nullptr;
  }

  return &fBranchesMap[name];
}
TObject * NStorageTree::GetBranchObject(const std::string & name)
{
  ///
  /// Return branch object
  ///
  auto * branch = GetBranch(name);
  if (!branch) {
    return nullptr;
  }
  return branch->GetObject();
}

void NStorageTree::SetBranchAddresses()
{
  ///
  /// Set branch addresses
  ///

  if (!fTree) {
    NLogError("NStorageTree::SetBranchAddresses:Tree is nullptr !!!");
    return;
  }

  // NLogTrace("Setting branch addresses ...");

  // Print size of branches map
  NLogTrace("NStorageTree::SetBranchAddresses: Setting branch addresses for %d branches ...", fBranchesMap.size());
  // fTree->SetBranchStatus("*", 0);
  for (auto & kv : fBranchesMap) {
    NLogTrace("NStorageTree::SetBranchAddresses: Setting branch address '%s' ...", kv.first.c_str());
    kv.second.SetBranchAddress(fTree);
  }
}

void NStorageTree::SetEnabledBranches(std::vector<std::string> branches, int status)
{
  ///
  /// Enable/disable branches
  ///

  // loop over all branches
  for (auto & kv : fBranchesMap) {
    if (branches.empty() || std::find(branches.begin(), branches.end(), kv.first) != branches.end()) {
      NLogTrace("%s branch '%s' ...", status == 1 ? "Enabling" : "Disabling", kv.first.c_str());
      kv.second.SetBranchStatus(status == 1 ? 1 : 0);
    }
    else {
      NLogTrace("%s branch '%s' ...", status == 1 ? "Disabling" : "Enabling", kv.first.c_str());
      kv.second.SetBranchStatus(status == 1 ? 0 : 1);
    }
  }
}

Long64_t NStorageTree::Merge(TCollection * list)
{
  ///
  /// Merge trees
  ///

  if (!list) {
    NLogError("NStorageTree::Merge: List is nullptr !!!");
    return -1;
  }
  if (list->IsEmpty()) {
    NLogError("NStorageTree::Merge: List is empty !!!");
    return -1;
  }
  // return 0;
  if (fTree == nullptr) {
    NLogError("NStorageTree::Merge: Tree is not initialized !!! Run 'NStorageTree::InitTree(...)' first !!!");
    return -1;
  }

  Long64_t nmerged = list->GetEntries();
  NLogTrace("NStorageTree::Merge: Merging %d trees into tree '%s' ...", list->GetEntries(), fTree->GetName());
  NLogTrace("NStorageTree::Merge: Merging %zu objects via NStorageTree::Merge ...", list->GetEntries());

  // The ranges cover the whole tree, so they are the union of what every worker recorded — taken in
  // one pass here rather than per filled point.
  if (fParameterRanges) {
    TIter                nextRanges(list);
    NStorageTree *       rangesObj = nullptr;
    while ((rangesObj = dynamic_cast<NStorageTree *>(nextRanges()))) {
      if (rangesObj == this) continue;
      if (rangesObj->GetParameterRanges()) fParameterRanges->Merge(rangesObj->GetParameterRanges());
    }
  }

  // Loop over all binning definitions in the list
  for (auto & kv : fBinning->GetDefinitions()) {
    NLogTrace("NStorageTree::Merge: Clearing ids in binning definition '%s' ...", kv.first.c_str());
    kv.second->GetIds().clear();
  }
  NBinningPoint * point = fBinning->GetPoint();

  TIter          next(list);
  NStorageTree * obj     = nullptr;
  THnSparse *    cSparse = (THnSparse *)fBinning->GetContent()->Clone();
  if (cSparse == nullptr) {
    NLogError("NHnSparseTree::Merge: Content is nullptr !!! Cannot merge and exiting ...");
    return 0;
  }

  // fBinning->GetContent()->Reset();
  THnSparse * binningContentNew = (THnSparse *)fBinning->GetContent()->Clone();
  binningContentNew->Reset();

  NLogTrace("NStorageTree::Merge: Number of entries in content: %lld", cSparse->GetNbins());
  Int_t *                                         cCoords = new Int_t[cSparse->GetNdimensions()];
  Long64_t                                        linBin  = 0;
  // One tick per mapped bin: this loop is what dominates a merge of many worker files, and it
  // is the only thing a caller can be told about while it runs.
  const bool                                      runOutput   = NLogger::GetRunOutput();
  const auto                                      mergeStart  = std::chrono::high_resolution_clock::now();
  const Long64_t                                  nBinsTotal  = cSparse->GetNbins();
  Long64_t                                        nBinsDone   = 0;
  std::unique_ptr<ROOT::Internal::THnBaseBinIter> iter{cSparse->CreateIter(true /*use axis range*/)};
  while ((linBin = iter->Next()) >= 0) {
    // Drawn before the bin's work, so a merge that stalls shows the phase started rather than
    // looking like it never began.
    if (runOutput) NUtils::ProgressBar(static_cast<int>(nBinsDone), static_cast<int>(nBinsTotal), mergeStart, "M    ");
    nBinsDone++;
    Double_t         v             = cSparse->GetBinContent(linBin, cCoords);
    Long64_t         idx           = cSparse->GetBin(cCoords);
    std::vector<int> cCoordsVector = NUtils::ArrayToVector(cCoords, cSparse->GetNdimensions());
    std::string      binCoordsStr  = NUtils::GetCoordsString(cCoordsVector, -1);
    NLogTrace("NStorageTree::Merge: Bin %lld(idx=%lld): %s content=%f", linBin, idx, binCoordsStr.c_str(), v);

    // if (linBin >= cSparse->GetNbins()) break;
    // continue;
    NLogTrace("NStorageTree::Merge: BEGIN linBin=%lld ===================================", linBin);
    bool found = false;

    while ((obj = dynamic_cast<NStorageTree *>(next()))) {
      if (found) break;
      if (obj == this || !obj) continue;
      NLogTrace("NHnSparseTree::Merge: Scanning object '%s' with %lld entries ...", obj->GetFileName().c_str(),
                obj->GetTree()->GetEntries());
      // continue;
      Long64_t binObj = cSparse->GetBin(cCoords, false);
      if (binObj < 0) {
        NLogTrace("NStorageTree::Merge: Bin %lld(idx=%lld): %s -> file='%s' binObj=%lld, skipping ...", linBin, idx,
                  binCoordsStr.c_str(), obj->GetFileName().c_str(), binObj);
        continue;
      }
      NLogTrace("NStorageTree::Merge: binObj=%lld", binObj);
      Long64_t binGlobal = (Long64_t)cSparse->GetBinContent(binObj);
      NLogTrace("NStorageTree::Merge: bcObj=%lld", binGlobal);
      // Long64_t bin = cSparse->GetBin(cCoords, false);
      Long64_t bin = obj->GetBinning()->GetContent()->GetBin(cCoords, false);

      if (bin < 0) {
        NLogTrace("NStorageTree::Merge: Bin %lld(idx=%lld): %s -> file='%s' bin=%lld, skipping ...", linBin, idx,
                  binCoordsStr.c_str(), obj->GetFileName().c_str(), bin);
        continue;
      }
      else {
        NLogTrace("NStorageTree::Merge: Bin %lld(idx=%lld): %s -> file='%s' is bin=%lld binGlobal=%lld", linBin, idx,
                  binCoordsStr.c_str(), obj->GetFileName().c_str(), bin, binGlobal);
      }
      NLogTrace("NStorageTree::Merge: bin=%lld obj->GetTree()->GetEntries()=%lld", bin, obj->GetTree()->GetEntries());
      if (bin < obj->GetTree()->GetEntries()) {
        // obj->Print();
        obj->GetEntry(bin, point);

        // point->SetEntryNumber(bin); // Set the entry number to the linear bin index

        // point->Print();
        // // FIXME: check why ids are not filled correctly when merging
        found = false;
        // std::vector<NBinningDef *> matchedDefinitions;
        NLogTrace("NHnSparseTree::Merge: Looping over all binning definitions to fill ids ...");
        for (auto & name : fBinning->GetDefinitionNames()) {
          // check if id
          auto binningDefIn = obj->GetBinning()->GetDefinition(name);
          if (binningDefIn) {
            NLogTrace("NHnSparseTree::Merge: Checking bin %lld to binning definition '%s' entry %lld  linBin=%d "
                      "binGlobal=%lld ...",
                      idx, name.c_str(), point->GetEntryNumber(), linBin, binGlobal);

            // binningDefIn->Print();
            // check if binGlobal is already in the binningDefIn->GetIds()
            if (std::find(binningDefIn->GetIds().begin(), binningDefIn->GetIds().end(), binGlobal) ==
                binningDefIn->GetIds().end()) {
              // binningDefIn->GetIds().push_back(binGlobal);
              NLogTrace("***** NHnSparseTree::Merge: Found and added %lld to definition '%s' Skipping ...", binGlobal,
                        name.c_str());
              continue;
            }
            NLogTrace("***** NHnSparseTree::Merge: ID %lld already exists in definition '%s', Found ...", binGlobal,
                      name.c_str());
            found = true;
            fBinning->SetCurrentDefinitionName(name);
            break;
          }
        }
        if (!found) {
          NLogWarning("NHnSparseTree::Merge: Bin %lld(idx=%lld): %s -> bin in obj='%s' is bin=%lld binGlobal=%lld "
                      "but no definition found, skipping ...",
                      linBin, idx, binCoordsStr.c_str(), obj->GetFileName().c_str(), bin, binGlobal);
          continue;
        }
        // Lopp over all branches in the object
        for (auto & kv : obj->GetBranchesMap()) {
          NLogTrace("NHnSparseTree::Merge: Merging branch '%s' ...", kv.first.c_str());
          if (kv.second.GetBranchStatus() == 0) {
            NLogTrace("NHnSparseTree::Merge: Branch '%s' is disabled !!! Skipping ...", kv.first.c_str());
            continue;
          }
          // Get the branch object
          TObject * branchObj = kv.second.GetObject();
          if (!branchObj) {
            NLogWarning("NHnSparseTree::Merge: Branch '%s' object is nullptr !!! Skipping ...", kv.first.c_str());
            continue;
          }

          NTreeBranch * b = GetBranch(kv.first);
          if (b == nullptr) {
            AddBranch(kv.first, kv.second.GetObject(), branchObj->IsA()->GetName());
            b = GetBranch(kv.first);
          }
          // Pass deleteExisting=false: the source branch owns this object and
          // already deletes it in GetEntry (de404cb). Deleting it here too
          // would be a use-after-free on macOS's strict allocator.
          b->SetAddress(branchObj, false); // Set the branch address
        }

        // FIXME: This is a workaround. Make it cleaner
        point->SetCoords(cCoords);
        point->SetEntryNumber(GetEntries());
        point->RecalculateStorageCoords(point->GetEntryNumber(), false);
        // point->Print();

        Fill(point, obj, true, {}, false);
        NLogTrace("NHnSparseTree::Merge: Filling point %s linBin=%d idx=%d entry_number=%d...", binCoordsStr.c_str(),
                  linBin, idx, point->GetEntryNumber());

        binningContentNew->SetBinContent(point->GetCoords(), point->GetEntryNumber());
      }
    }
    NLogTrace("NHnSparseTree::Merge: END linBin=%lld ===================================", linBin);
    next.Reset(); // Reset the iterator to start from the beginning again
  }

  // Close the bar: this is the `current == total` call, which prints its newline, so the caller's
  // "merge done" line starts on a row of its own.
  if (runOutput) NUtils::ProgressBar(static_cast<int>(nBinsTotal), static_cast<int>(nBinsTotal), mergeStart, "M    ");

  delete fBinning->GetContent();
  fBinning->SetContent(binningContentNew);

  // closing all merged files
  while ((obj = dynamic_cast<NStorageTree *>(next()))) {
    NLogTrace("NStorageTree::Merge: Closing file '%s' ...", obj->GetFileName().c_str());
    obj->Close(false);
  }

  delete cSparse;
  delete[] cCoords;

  return nmerged;
}

} // namespace Ndmspc
