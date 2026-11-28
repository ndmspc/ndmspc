#include <chrono>
#include <cmath>
#include <cstddef>
#include <ctime>
#include <numbers>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>
#include "TAxis.h"
#include <TDirectory.h>
#include <TObject.h>
#include <TList.h>
#include <TROOT.h>
#include <THnSparse.h>
#include <TH1.h>
#include <TCanvas.h>
#include <atomic>
#include <unistd.h>
#include <chrono>
#include <TSystem.h>
#include <TMap.h>
#include <TObjString.h>
#include <TTree.h>
#include <TKey.h>
#include <TBufferJSON.h>
#include <sys/poll.h>
#include <zmq.h>
#include "NParameters.h"
#include "NLogString.h"
#include "NStorageTree.h"
#include "NBinning.h"
#include "NBinningDef.h"
#include "NDimensionalExecutor.h"
#include "NDimensionalIpcRunner.h"
#include "NGnThreadData.h"
#include "NLogger.h"
#include "NTreeBranch.h"
#include "NUtils.h"
#include "NStorageTree.h"
#include "NGnNavigator.h"
#include "NGnTree.h"

/// \cond CLASSIMP
ClassImp(Ndmspc::NGnTree);
/// \endcond

namespace Ndmspc {

/**
 * @brief Global pointer to the HTTP handler map.
 *
 * This variable holds a pointer to the global HttpHandlerMap instance,
 * which is used to manage HTTP request handlers within the application.
 * It is initialized to nullptr and should be set during application startup.
 */

NGnTree::NGnTree() : TObject() {}

NGnTree::NGnTree(std::vector<TAxis *> axes, std::string filename, std::string treename) : TObject(), fInput(nullptr)
{
  ///
  /// Constructor
  ///
  if (axes.empty()) {
    NLogError("NGnTree::NGnTree: No axes provided, binning is nullptr.");
    MakeZombie();
    return;
  }
  // For workers, use a dummy filename since tree will be reinitialized with proper temp file in workerData.Init()
  std::string outFile = filename;
  if (gSystem->Getenv("NDMSPC_WORKER_ENDPOINT") && filename.empty()) {
    outFile = ":memory:";
  }
  fBinning     = new NBinning(axes);
  fTreeStorage = new NStorageTree(fBinning);
  fTreeStorage->InitTree(outFile, treename);
  fNavigator = new NGnNavigator();
  fNavigator->SetGnTree(this);
}
NGnTree::NGnTree(TObjArray * axes, std::string filename, std::string treename) : TObject(), fInput(nullptr)
{
  ///
  /// Constructor
  ///

  if (axes == nullptr) {
    NLogError("NGnTree::NGnTree: Axes TObjArray is nullptr.");
    MakeZombie();
    return;
  }

  if (axes == nullptr || axes->GetEntries() == 0) {
    // `||`, not `&&`: the old test dereferenced a null `axes` to read GetEntries(), and an empty axis list
    // left the tree with no storage at all — which `Process` then dereferenced.
    NLogError("NGnTree::NGnTree: No axes provided, binning is nullptr.");
    MakeZombie();
    return;
  }
  // For workers, use a dummy filename since tree will be reinitialized with proper temp file in workerData.Init()
  std::string outFile = filename;
  if (gSystem->Getenv("NDMSPC_WORKER_ENDPOINT") && filename.empty()) {
    outFile = ":memory:";
  }
  fBinning     = new NBinning(axes);
  fTreeStorage = new NStorageTree(fBinning);
  fTreeStorage->InitTree(outFile, treename);
  fNavigator = new NGnNavigator();
  fNavigator->SetGnTree(this);
}

NGnTree::NGnTree(NGnTree * ngnt, std::string filename, std::string treename) : TObject(), fInput(nullptr)
{
  ///
  /// Constructor
  ///
  if (ngnt == nullptr) {
    NLogError("NGnTree::NGnTree: NGnTree is nullptr.");
    MakeZombie();
    return;
  }

  if (ngnt->GetBinning() == nullptr) {
    NLogError("NGnTree::NGnTree: Binning in NGnTree is nullptr.");
    MakeZombie();
    return;
  }

  // For workers, use a dummy filename since tree will be reinitialized with proper temp file in workerData.Init()
  std::string outFile = filename;
  if (gSystem->Getenv("NDMSPC_WORKER_ENDPOINT") && filename.empty()) {
    outFile = ":memory:";
  }
  // TODO: Import binning from user
  fBinning     = (NBinning *)ngnt->GetBinning()->Clone();
  fTreeStorage = new NStorageTree(fBinning);
  fTreeStorage->InitTree(outFile, treename);
  fNavigator = new NGnNavigator();
  fNavigator->SetGnTree(this);
}

NGnTree::NGnTree(NBinning * b, NStorageTree * s)
    : TObject(), fBinning(b), fTreeStorage(s), fInput(nullptr), fOwnsBinning(false), fOwnsTreeStorage(false)
{
  ///
  /// Constructor
  ///
  if (fBinning == nullptr) {
    NLogError("NGnTree::NGnTree: Binning is nullptr.");
    MakeZombie();
  }
  if (s == nullptr) {
    fTreeStorage = new NStorageTree(fBinning);
    fTreeStorage->InitTree("", "ngnt");
    fOwnsTreeStorage = true;
  }

  if (fTreeStorage == nullptr) {
    NLogError("NGnTree::NGnTree: Storage tree is nullptr.");
    MakeZombie();
  }

  // fBinning->Initialize();
  //
  // TODO: Check if this is needed
  fTreeStorage->SetBinning(fBinning);
  fBinning->GetPoint()->SetTreeStorage(fTreeStorage);
  fNavigator = new NGnNavigator();
  fNavigator->SetGnTree(this);
}
NGnTree::NGnTree(THnSparse * hns, std::string parameterAxis, const std::string & outFileName, json cfg)
    : TObject(), fInput(nullptr)
{
  ///
  /// Import THnSparse as NGnTree and use given parameter axis as result parameter
  ///

  std::map<std::string, std::vector<std::vector<int>>> b;
  TObjArray *                                          axes             = new TObjArray();
  int                                                  parameterAxisIdx = -1;
  std::vector<std::string>                             labels;
  for (int i = 0; i < hns->GetNdimensions(); i++) {
    TAxis * axisIn = (TAxis *)hns->GetAxis(i);
    // check if parameterAxis matches axis name
    if (parameterAxis.compare(axisIn->GetName()) == 0) {
      parameterAxisIdx = i;
      TAxis * a        = hns->GetAxis(parameterAxisIdx);
      for (int bin = 1; bin <= a->GetNbins(); bin++) {
        // NLogInfo("Axis bin %d label: %s", bin, axis->GetBinLabel(bin));
        labels.push_back(a->GetBinLabel(bin));
      }
      continue;
    }

    TAxis * axis = (TAxis *)axisIn->Clone();

    // set labels
    if (axisIn->IsAlphanumeric()) {
      NLogTrace("Setting axis '%s' labels from input THnSparse", axis->GetName());
      for (int bin = 1; bin <= axisIn->GetNbins(); bin++) {
        std::string label = axisIn->GetBinLabel(bin);
        if (!labels.empty()) axis->SetBinLabel(bin, axisIn->GetBinLabel(bin));
      }
    }

    axes->Add(axis);
    b[axis->GetName()] = {{1}};
  }

  // json cfg;
  cfg["_parameterAxis"] = parameterAxisIdx;
  cfg["_labels"]        = labels;

  // return nullptr;
  NLogDebug("Importing THnSparse as NGnTree with parameter axis '%s' (index %d) ...", parameterAxis.c_str(),
            parameterAxisIdx);
  NGnTree * ngnt = new NGnTree(axes, outFileName);
  NLogDebug("Created NGnTree for THnSparse import ...");
  if (ngnt->IsZombie()) {
    NLogError("NGnTree::Import: Failed to create NGnTree !!!");
    MakeZombie();
    return;
  }
  // ngnt->GetStorageTree()->GetTree()->GetUserInfo()->Add(hns->Clone());
  // Get env variable for tmp dir $NDMSPC_TMP_DIR
  const char * tmpDirStr = gSystem->Getenv("NDMSPC_TMP_DIR");

  std::string tmpDir;

  if (tmpDirStr && std::strlen(tmpDirStr) > 0) {
    tmpDir = tmpDirStr;
  }
  else {
    tmpDir = "/tmp";
  }
  // Use a unique file per import call to avoid collisions on repeated runs.
  std::string tmpFilename = tmpDir + "/ngnt_imported_input" + std::to_string(gSystem->GetPid()) + "_" +
                            std::to_string(static_cast<long long>(gSystem->Now())) + ".root";

  cfg["inputFilename"] = tmpFilename;
  cfg["inputObj"]      = "test";
  TFile * f            = NUtils::OpenFile(tmpFilename, "RECREATE");
  if (!f || f->IsZombie()) {
    NLogError("NGnTree::Import: Cannot create temporary file '%s' for input !!!", tmpFilename.c_str());
    SafeDelete(ngnt);
    MakeZombie();
    return;
  }

  hns->Write("test", TObject::kSingleKey);
  f->Close();
  delete f;
  // NGnTree *   ngntIn      = new NGnTree(axes, tmpFilename);
  // if (ngntIn->IsZombie()) {
  //   NLogError("NGnTree::Import: Failed to create NGnTree for input !!!");
  //   SafeDelete(ngnt);
  //   MakeZombie();
  //   return;
  // }
  // // ngntIn->GetStorageTree()->GetTree()->GetUserInfo()->Add(hns->Clone());
  // ngntIn->GetOutput("default")->Add(hns->Clone("test"));
  // ngntIn->Close(true);
  // ngnt->SetInput(NGnTree::Open(tmpFilename)); // Set input to self

  ngnt->GetBinning()->AddBinningDefinition("default", b);
  ngnt->InitParameters(cfg["_labels"].get<std::vector<std::string>>());

  Ndmspc::NGnProcessFuncPtr processFunc = [](Ndmspc::NBinningPoint * point, TList * /*output*/, TList * outputPoint,
                                             int /*threadId*/) {
    // NLogInfo("Thread ID: %d", threadId);
    // point->Print();
    json cfg = point->GetCfg();

    TFile * fIn = point->GetTempObject("inFile") ? (TFile *)point->GetTempObject("inFile") : nullptr;

    THnSparse * hns = point->GetTempObject("inputObj") ? (THnSparse *)point->GetTempObject("inputObj") : nullptr;
    if (!fIn) {
      std::string inFilename = cfg["inputFilename"].get<std::string>();
      NLogDebug("NGnTree::Import: Opening input file '%s' ...", inFilename.c_str());
      TFile * fTmp = gFile;
      fIn          = NUtils::OpenFile(inFilename);
      if (!fIn || fIn->IsZombie()) {
        NLogError("NGnTree::Import: Cannot open input file '%s' !!!", inFilename.c_str());
        return;
      }
      point->SetTempObject("inFile", fIn);
      gFile = fTmp; // Restore global file pointer to avoid issues with ROOT's global state in multi-threaded context

      if (hns) delete hns; // Clean up any existing hns to avoid memory leak
      hns = (THnSparse *)fIn->Get(cfg["inputObj"].get<std::string>().c_str());
      if (hns == nullptr) {
        NLogError("NGnTree::Import: THnSparse 'hns' not found in storage tree !!!");
        return;
      }
      point->SetTempObject("inputObj", hns);
    }

    // NGnTree * ngntIn = point->GetInput();
    // if (!ngntIn) {
    //   NLogError("NGnTree::Import: Input NGnTree is nullptr !!!");
    //   return;
    // }
    // // ngntIn->Print();

    // hns->Print("all");

    int                           axisIdx = cfg["_parameterAxis"].get<int>();
    std::vector<std::vector<int>> ranges;
    // set ranges from point storage coords
    int iAxis = 0;
    for (int i = 0; i < hns->GetNdimensions(); i++) {
      if (i == axisIdx) continue; // skip parameter axis
      int coord = point->GetStorageCoords()[iAxis++];
      ranges.push_back({i, coord, coord});
      // NLogInfo("Setting axis %d range to [%d, %d]", i, coord, coord);
    }

    NUtils::SetAxisRanges(hns, ranges);
    TH1 * h = hns->Projection(axisIdx, "O");
    if (!h) {
      NLogError("NGnTree::Import: Projection of THnSparse failed !!!");
      delete h;
      return;
    }
    if (h->GetEntries() > 0) {
      NParameters * params = point->GetParameters();
      if (params) {
        std::string info;
        for (int bin = 1; bin <= h->GetNbinsX(); bin++) {
          info += TString::Format("%s: %f +/- %f; ", h->GetXaxis()->GetBinLabel(bin), h->GetBinContent(bin),
                                  h->GetBinError(bin));
          params->SetParameter(bin, h->GetBinContent(bin), h->GetBinError(bin));
        }
        NLogTrace("NGnTree::NGnTree: Found '%s' %s !!!", point->GetString().c_str(), info.c_str());
      }
      // outputPoint->Add(hParams);
      outputPoint->Add(h);

      // For resource-monitor/stat import, cfg may only contain _parameterAxis
      // and _labels. In that mode, we only need the projected histogram above.
      // Skip optional external-object import when filename/objects are absent.
      if (!cfg.contains("filename") || !cfg["filename"].is_string() || !cfg.contains("objects") ||
          !cfg["objects"].is_object()) {
        return;
      }

      std::string filename = cfg["filename"].get<std::string>();
      TFile *     f        = (TFile *)point->GetTempObject("file");
      if (!f || filename.compare(f->GetName()) != 0) {
        if (f) {
          NLogDebug("NGnTree::Import: Closing previously opened file '%s' ...", f->GetName());
          f->Close();
        }
        NLogDebug("NGnTree::Import: Opening file '%s' ...", filename.c_str());
        f = NUtils::OpenFile(filename);
        if (!f || f->IsZombie()) {
          NLogError("NGnTree::Import: Cannot open file '%s' !!!", filename.c_str());
          return;
        }
        point->SetTempObject("file", f);
      }

      std::string axisObjectDefaultFormat =
          (cfg.contains("axisObjectDefaultFormat") && cfg["axisObjectDefaultFormat"].is_string())
              ? cfg["axisObjectDefaultFormat"].get<std::string>()
              : "%.2f_%.2f";
      std::string axisDefaultSeparator =
          (cfg.contains("axisDefaultSeparator") && cfg["axisDefaultSeparator"].is_string())
              ? cfg["axisDefaultSeparator"].get<std::string>()
              : "/";
      bool dryrun = false;
      if (cfg.contains("dryrun") && cfg["dryrun"].is_boolean()) {
        dryrun = cfg["dryrun"].get<bool>();
      }

      if (dryrun) {
        NLogInfo("NGnTree::Import (dryrun): '%s' ...", point->GetString().c_str());
      }

      // loop over all object in cfg["objects"]
      for (auto & [objName, objCfg] : cfg["objects"].items()) {
        std::string objPath = NGnTree::BuildObjectPath(cfg, objCfg, point);

        if (dryrun) {
          NLogInfo("NGnTree::Import (dryrun): would retrieve object '%s'", objPath.c_str());
          continue;
        }

        if (point->GetEntryNumber() == 0) {
          NLogInfo("NGnTree::Import: Retrieving object '%s' from file '%s' ...", objPath.c_str(),
                   cfg["filename"].get<std::string>().c_str());
        }
        TObject * obj = f->Get(objPath.c_str());
        if (!obj) {
          if (point->GetEntryNumber() == 0) {
            NLogWarning("NGnTree::Import: Cannot get object '%s' from file '%s' !!!", objPath.c_str(),
                        cfg["filename"].get<std::string>().c_str());
          }
          continue;
        }

        if (obj->InheritsFrom(TCanvas::Class())) {
          TCanvas * cObj = (TCanvas *)obj;
          cObj->SetName(objName.c_str());
        }
        outputPoint->Add(obj->Clone(objName.c_str()));
      }
      // f->Close();
    }
    else {
      // NLogWarning("NGnTree::Import: No entries in projected histogram for point '%s' !!!",
      // point->GetString().c_str());
      delete h;
    }
  };

  // Define the begin function which is executed before processing all points
  Ndmspc::NGnBeginFuncPtr beginFunc = [](Ndmspc::NBinningPoint * /*point*/, int /*threadId*/) {
    // NLogInfo("Starting processing ...");
    NUtils::DisableObjectAutoRegistration();
  };

  // Define the end function which is executed after processing all points
  Ndmspc::NGnEndFuncPtr endFunc = [](Ndmspc::NBinningPoint * point, int /*threadId*/) {
    TFile * f = (TFile *)point->GetTempObject("inFile");
    if (f) {
      NLogDebug("NGnTree::Import: Closing input file '%s' ...", f->GetName());
      f->Close();
    }
  };

  // NUtils::SetAxisRanges(, std::vector<std::vector<int>> ranges)
  ngnt->Process(processFunc, cfg, "default", beginFunc, endFunc);
  // ngnt->Close(true);

  // Release transient objects created for this import call. Keeping them
  // alive across repeated imports can accumulate ROOT state and lead to
  // hangs on subsequent calls.
  // if (ngnt->GetInput()) {
  //   // ngnt->GetInput()->Close(false);
  //   delete ngnt->GetInput();
  //   ngnt->SetInput(nullptr);
  // }
  // delete ngntIn;
  delete ngnt;

  // Remove tmp file
  gSystem->Exec(TString::Format("rm -f %s", tmpFilename.c_str()));
}

NGnTree::~NGnTree()
{
  ///
  /// Destructor
  ///

  if (fOwnsBinning) {
    SafeDelete(fBinning);
  }
  if (fOwnsTreeStorage) {
    SafeDelete(fTreeStorage);
  }
  SafeDelete(fNavigator);
  SafeDelete(fParameters);
}
void NGnTree::Print(Option_t * option) const
{
  ///
  /// Print object
  ///

  TString opt = option;

  // Print list of axes
  NLogInfo("NGnTree::Print: Printing NGnTree object [ALL] ...");
  if (fBinning) {
    fBinning->Print(option);
  }
  else {
    NLogError("Binning is not initialized in NGnTree !!!");
  }
  if (fTreeStorage) {
    fTreeStorage->Print(option);
  }
  else {
    NLogError("Storage tree is not initialized in NGnTree !!!");
  }
}

void NGnTree::Draw(Option_t * /*option*/)
{
  ///
  /// Draw object
  ///

  NLogInfo("NGnTree::Draw: Drawing NGnTree object [not implemented yet]...");
}

bool NGnTree::Process(NGnProcessFuncPtr func, const json & cfg, std::string binningName, NGnBeginFuncPtr beginFunc,
                      NGnEndFuncPtr endFunc)
{
  ///
  /// Process the sparse object with the given function
  ///

  if (!fBinning) {
    NLogError("Binning is not initialized in NGnTree !!!");
    return false;
  }

  // A tree whose construction failed is a zombie with no storage, and the setup below dereferences it
  // (`fTreeStorage->GetTree()->GetName()`). Refusing here turns a segfault into a reported failure.
  if (fTreeStorage == nullptr || fTreeStorage->GetTree() == nullptr) {
    NLogError("NGnTree::Process: no storage tree; the NGnTree was not initialised (is it a zombie?)");
    return false;
  }

  NBinning * binningIn = (NBinning *)fBinning->Clone();

  std::vector<std::string> defNames = fBinning->GetDefinitionNames();
  if (!binningName.empty()) {
    // Check if binning definitions exist
    if (std::find(defNames.begin(), defNames.end(), binningName) == defNames.end()) {
      NLogError("Binning definition '%s' not found in NGnTree !!!", binningName.c_str());
      return false;
    }
    defNames.clear();
    defNames.push_back(binningName);
  }

  fBinning->Reset();
  fBinning->SetCfg(cfg); // Set configuration to binning point
  bool rc = Process(func, defNames, cfg, binningIn, beginFunc, endFunc);
  if (!rc) {
    NLogError("NGnTree::Process: Processing failed !!!");
    return false;
  }
  // bool rc = false;
  return true;
}

bool NGnTree::Process(NGnProcessFuncPtr func, const std::vector<std::string> & defNames, const json & cfg,
                      NBinning * binningIn, NGnBeginFuncPtr beginFunc, NGnEndFuncPtr endFunc)
{
  ///
  /// Process the sparse object with the given function
  ///

  // RAII guard to track nested Process() invocations in this process.
  struct NestingGuard {
    NestingGuard() { NGnTree::IncProcessNesting(); }
    ~NestingGuard() { NGnTree::DecProcessNesting(); }
  } _nesting_guard;

  NLogInfo("NGnTree::Process: Starting processing with %zu definitions ...", defNames.size());
  const bool runOutput = NLogger::GetRunOutput();
  bool       batch     = gROOT->IsBatch();
  gROOT->SetBatch(kTRUE);

  NUtils::DisableObjectAutoRegistration();


  std::string storagePostfix = fTreeStorage ? fTreeStorage->GetPostfix() : "";
  if (storagePostfix.empty() && fTreeStorage) {
    const std::string storageFileName = fTreeStorage->GetFileName();
    if (!storageFileName.empty()) {
      storagePostfix = gSystem->BaseName(storageFileName.c_str());
    }
  }
  if (storagePostfix.empty()) {
    storagePostfix = "ndmspc.root";
  }

  // --- Worker mode: run as a remote TCP worker ---
  if (const char * workerEndpoint = gSystem->Getenv("NDMSPC_WORKER_ENDPOINT")) {
    size_t workerIndex = 0;
    if (const char * envIdx = gSystem->Getenv("NDMSPC_WORKER_INDEX")) {
      try {
        workerIndex = static_cast<size_t>(std::stoul(envIdx));
      }
      catch (...) {
      }
    }
    NLogInfo("NGnTree::Process: Worker mode — connecting to %s as worker %zu", workerEndpoint, workerIndex);

    // const char * tmpDirEnv  = gSystem->Getenv("NDMSPC_TMP_DIR");
    // jobDir and treeName will be received from master via INIT
    // For now init NGnThreadData with a placeholder filename; Init() will be called with real paths
    Ndmspc::NGnThreadData workerData;

    void *            ctx      = zmq_ctx_new();
    void *            dealer   = zmq_socket(ctx, ZMQ_DEALER);
    const std::string identity = Ndmspc::NDimensionalIpcRunner::BuildWorkerIdentity(workerIndex);
    zmq_setsockopt(dealer, ZMQ_IDENTITY, identity.data(), identity.size());
    int timeoutMs = 1000;
    zmq_setsockopt(dealer, ZMQ_RCVTIMEO, &timeoutMs, sizeof(timeoutMs));
    zmq_connect(dealer, workerEndpoint);
    Ndmspc::NDimensionalIpcRunner::SendFrames(dealer, {"READY"});

    // Wait for INIT
    const auto initDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    bool       initOk       = false;
    while (!initOk) {
      std::vector<std::string> frames;
      if (!Ndmspc::NDimensionalIpcRunner::ReceiveFrames(dealer, frames)) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          if (std::chrono::steady_clock::now() > initDeadline) break;
          continue;
        }
        break;
      }
      // INIT frames: "INIT", workerIdx, sessionId, resultsDir, treeName[, tmpDir, tmpResultsDir]
      if (frames.size() >= 1 && frames[0] == "STOP") {
        NLogRun("NGnTree::Process: Worker received STOP before INIT — session already finished, exiting.");

        // A late worker can start executing the user macro before INIT arrives;
        // in that case some macros may already have created/truncated an output
        // file path. Since this worker never received INIT and never processed
        // tasks, remove that pre-initialized file to avoid corrupting the
        // supervisor's final merged output.
        if (fTreeStorage) {
          const std::string preInitFile = fTreeStorage->GetFileName();
          if (!preInitFile.empty()) {
            gSystem->Unlink(preInitFile.c_str());
          }
        }

        zmq_close(dealer);
        zmq_ctx_term(ctx);
        gROOT->SetBatch(batch);
        return true;
      }
      if (frames.size() >= 5 && frames[0] == "INIT") {
        workerIndex                        = static_cast<size_t>(std::stoul(frames[1]));
        const std::string & sessionId      = frames[2];
        const std::string & initResultsDir = frames[3];
        const std::string & initTreeName   = frames[4];

        // Apply env vars sent by supervisor — these override the worker's inherited environment
        if (frames.size() >= 7) {
          if (!frames[5].empty()) gSystem->Setenv("NDMSPC_TMP_DIR", frames[5].c_str());
          if (!frames[6].empty()) gSystem->Setenv("NDMSPC_TMP_RESULTS_DIR", frames[6].c_str());
        }
        // Fallback: if NDMSPC_TMP_RESULTS_DIR is still unset/empty, use NDMSPC_TMP_DIR
        if (!gSystem->Getenv("NDMSPC_TMP_RESULTS_DIR") || gSystem->Getenv("NDMSPC_TMP_RESULTS_DIR")[0] == '\0') {
          const char * tmpDirEnv = gSystem->Getenv("NDMSPC_TMP_DIR");
          if (tmpDirEnv && tmpDirEnv[0] != '\0') gSystem->Setenv("NDMSPC_TMP_RESULTS_DIR", tmpDirEnv);
        }

        // Local work file — always on this machine's NDMSPC_TMP_DIR
        const char *      localTmpEnv = gSystem->Getenv("NDMSPC_TMP_DIR");
        const std::string localBase   = localTmpEnv ? localTmpEnv : "/tmp";
        const std::string localFile =
            localBase + "/.ndmspc/tmp/" + sessionId + "/" + std::to_string(workerIndex) + "/" + storagePostfix;

        // Results file — on shared FS; supervisor reads from here to merge
        const std::string resultsFile = initResultsDir + "/" + std::to_string(workerIndex) + "/" + storagePostfix;

        bool rc =
            workerData.Init(workerIndex, func, beginFunc, endFunc, this, binningIn, fInput, localFile, initTreeName);
        if (!rc) {
          NLogError("NGnTree::Process: Worker failed to initialize NGnThreadData");
          zmq_close(dealer);
          zmq_ctx_term(ctx);
          return false;
        }
        // If results dir differs from local dir, tell TaskLoop to copy after Close(true)
        if (resultsFile != localFile) {
          workerData.SetResultsFilename(resultsFile);
        }
        workerData.SetCfg(cfg);
        Ndmspc::NDimensionalIpcRunner::SendFrames(dealer, {"ACK"});
        initOk = true;
      }
    }
    if (!initOk) {
      NLogError("NGnTree::Process: Worker did not receive INIT from supervisor");
      zmq_close(dealer);
      zmq_ctx_term(ctx);
      return false;
    }

    Ndmspc::NDimensionalIpcRunner::TaskLoop(dealer, workerIndex, &workerData);
    zmq_close(dealer);
    zmq_ctx_term(ctx);
    gROOT->SetBatch(batch);
    return true;
  }
  // --- End worker mode ---

  int nThreads = ROOT::GetThreadPoolSize(); // Get the number of threads to use
  if (nThreads < 1) nThreads = 1;
  if (nThreads > 1) {
    NLogInfo("NGnTree::Process: Running with %d threads ...", nThreads);
    // Do not enable ROOT IMT here unconditionally; it will be enabled later
    // only when execution mode is 'thread' to avoid initializing ROOT/Cling
    // in the supervisor when using IPC (separate worker processes).
  }

  // Support colon-separated per-level configuration (e.g. "ipc:ipc") by
  // picking the token that corresponds to the current Process() nesting.
  int nesting   = NGnTree::GetProcessNesting();
  int pickIndex = (nesting > 0) ? (nesting - 1) : 0;

  auto pick_token = [](const char * envVal, int idx, const char * def) -> std::string {
    if (!envVal || envVal[0] == '\0') return def ? std::string(def) : std::string();
    std::string s(envVal);
    size_t      start = 0;
    int         cur   = 0;
    while (true) {
      size_t      pos   = s.find(':', start);
      std::string token = (pos == std::string::npos) ? s.substr(start) : s.substr(start, pos - start);
      if (cur == idx) return token;
      if (pos == std::string::npos) break;
      start = pos + 1;
      ++cur;
    }
    size_t last_colon = s.rfind(':');
    if (last_colon == std::string::npos) return s;
    return s.substr(last_colon + 1);
  };

  std::string  executionMode = "thread";
  const char * envMode       = gSystem->Getenv("NDMSPC_EXECUTION_MODE");
  const bool   modeExplicit  = (envMode && envMode[0] != '\0');
  if (modeExplicit) {
    if (std::string(envMode).find(':') != std::string::npos) {
      executionMode = pick_token(envMode, pickIndex, "ipc");
    }
    else {
      executionMode = envMode;
    }
  }

  // If the user did not explicitly set execution mode, and this is a
  // nested Process() invocation, default to local IPC with a single
  // process — set environment variables so the debug log and later
  // code see the intended defaults.
  if (!modeExplicit && nesting > 0) {
    if (!gSystem->Getenv("NDMSPC_EXECUTION_MODE") || gSystem->Getenv("NDMSPC_EXECUTION_MODE")[0] == '\0') {
      gSystem->Setenv("NDMSPC_EXECUTION_MODE", "ipc");
      executionMode = "ipc";
    }
    if (!gSystem->Getenv("NDMSPC_MAX_PROCESSES") || gSystem->Getenv("NDMSPC_MAX_PROCESSES")[0] == '\0') {
      gSystem->Setenv("NDMSPC_MAX_PROCESSES", "1");
    }
  }

  // Quick debug: print PID, nesting/pickIndex and chosen tokens for troubleshooting
  {
    const char * envMax     = gSystem->Getenv("NDMSPC_MAX_PROCESSES");
    const char * envModeRaw = gSystem->Getenv("NDMSPC_EXECUTION_MODE");
    NLogInfo("NGnTree::Process: DBG PID=%d nesting=%d pickIndex=%d executionMode='%s' NDMSPC_EXECUTION_MODE='%s' "
             "NDMSPC_MAX_PROCESSES='%s'",
             static_cast<int>(getpid()), nesting, pickIndex, executionMode.c_str(), envModeRaw ? envModeRaw : "<unset>",
             envMax ? envMax : "<unset>");
  }

  std::string normalizedMode = executionMode;
  std::transform(normalizedMode.begin(), normalizedMode.end(), normalizedMode.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (normalizedMode == "process") normalizedMode = "ipc";

  bool   useProcessIpc       = (normalizedMode == "ipc" || normalizedMode == "tcp");
  bool   useTcp              = (normalizedMode == "tcp");
  size_t nProcesses          = static_cast<size_t>(nThreads);
  bool   ndmspcNProcExplicit = false;
  bool   rootThreadsExplicit = false;

  if (const char * envNdmspcNProc = gSystem->Getenv("NDMSPC_MAX_PROCESSES")) {
    ndmspcNProcExplicit = true;
    try {
      std::string sel = envNdmspcNProc;
      if (sel.find(':') != std::string::npos) {
        sel = pick_token(envNdmspcNProc, pickIndex, nullptr);
      }
      nProcesses = std::max<size_t>(1, static_cast<size_t>(std::stoll(sel)));
    }
    catch (...) {
      NLogWarning("NGnTree::Process: Invalid NDMSPC_MAX_PROCESSES='%s', using default=%zu", envNdmspcNProc, nProcesses);
    }
  }
  else if (const char * envNProc = gSystem->Getenv("ROOT_MAX_THREADS")) {
    // Backward-compatible fallback when NDMSPC_MAX_PROCESSES is not set.
    try {
      nProcesses          = std::max<size_t>(1, static_cast<size_t>(std::stoll(envNProc)));
      rootThreadsExplicit = true;
    }
    catch (...) {
      NLogWarning("NGnTree::Process: Invalid ROOT_MAX_THREADS='%s', using default=%zu", envNProc, nProcesses);
    }
  }

  // Keep explicit NDMSPC_EXECUTION_MODE settings authoritative.
  // If mode is not explicitly set, default to local IPC when the user has
  // explicitly configured process/thread counts (even if the value is 1),
  // or when more than one process is requested.
  if (modeExplicit) {
    if (normalizedMode == "thread") {
      useProcessIpc = false;
      useTcp        = false;
    }
    else if (normalizedMode == "tcp") {
      useProcessIpc = true;
      useTcp        = true;
    }
    else if (normalizedMode == "ipc") {
      useProcessIpc = true;
      useTcp        = false;
    }
    else {
      NLogWarning("NGnTree::Process: Unknown NDMSPC_EXECUTION_MODE='%s', falling back to auto mode selection.",
                  executionMode.c_str());
      useProcessIpc = (nProcesses > 1);
      useTcp        = false;
    }
  }
  else if (ndmspcNProcExplicit || rootThreadsExplicit || nProcesses > 1) {
    // If the user explicitly set NDMSPC_MAX_PROCESSES or ROOT_MAX_THREADS
    // we prefer IPC mode so that per-process behaviour (and per-level
    // token selection) is honoured, even when the value is 1.
    useProcessIpc  = true;
    useTcp         = false;
    executionMode  = "ipc";
    normalizedMode = "ipc";
  }

  if (ndmspcNProcExplicit && normalizedMode == "thread" && nProcesses > 1) {
    NLogWarning("NGnTree::Process: NDMSPC_MAX_PROCESSES=%zu is set, but NDMSPC_EXECUTION_MODE=thread disables IPC.",
                nProcesses);
  }

  // Enable ROOT multithreading only when running in threaded (in-process) mode.
  if (!useProcessIpc && nThreads > 1) {
    NUtils::EnableMT(nThreads);
  }

  const size_t workerObjectCount =
      useProcessIpc ? std::max(static_cast<size_t>(nThreads), nProcesses) : static_cast<size_t>(nThreads);
  std::vector<Ndmspc::NGnThreadData> threadDataVector(workerObjectCount);

  json cfgRuntime         = cfg;
  int  monitorWorkerCount = static_cast<int>(workerObjectCount);
  if (const char * envNdmspcNProc = gSystem->Getenv("NDMSPC_MAX_PROCESSES")) {
    try {
      long long parsed = std::stoll(envNdmspcNProc);
      if (parsed > 0) {
        monitorWorkerCount = static_cast<int>(parsed);
      }
      else {
        NLogWarning("NGnTree::Process: NDMSPC_MAX_PROCESSES='%s' is not > 0; using workerObjectCount=%d for resource "
                    "monitor axis.",
                    envNdmspcNProc, monitorWorkerCount);
      }
    }
    catch (...) {
      NLogWarning(
          "NGnTree::Process: Invalid NDMSPC_MAX_PROCESSES='%s'; using workerObjectCount=%d for resource monitor axis.",
          envNdmspcNProc, monitorWorkerCount);
    }
  }
  cfgRuntime["_ndmspc"]["workerCount"] = monitorWorkerCount;

  NLogInfo(
      "NGnTree::Process: executionMode='%s', useProcessIpc=%d, ROOT threads=%d, ipcProcesses=%zu, workerObjects=%zu",
      executionMode.c_str(), useProcessIpc ? 1 : 0, nThreads, nProcesses, workerObjectCount);

  const char *      tmpDirEnv = gSystem->Getenv("NDMSPC_TMP_DIR");
  std::string       tmpDir;
  const char *      launchCwdEnv = gSystem->WorkingDirectory();
  const std::string launchCwd = (launchCwdEnv && launchCwdEnv[0] != '\0') ? std::string(launchCwdEnv) : std::string();
  if (tmpDirEnv && tmpDirEnv[0] != '\0') {
    tmpDir = tmpDirEnv;
  }
  else {
    TString tmpDirPrefix = fTreeStorage->GetPrefix();
    // Use storage prefix only if it is a local path (not a remote URL)
    if (!(tmpDirPrefix.BeginsWith("root://") || tmpDirPrefix.BeginsWith("http://") ||
          tmpDirPrefix.BeginsWith("https://"))) {
      tmpDir = tmpDirPrefix.Data();
    }
    if (tmpDir.empty()) tmpDir = "/tmp";
  }
  // If tmpDir contains a remote protocol (e.g. root://, http://) treat it as absolute
  bool tmpDirIsRemote = (tmpDir.find("://") != std::string::npos);
  if (!tmpDir.empty() && !tmpDirIsRemote && !gSystem->IsAbsoluteFileName(tmpDir.c_str()) && !launchCwd.empty()) {
    tmpDir = launchCwd + "/" + tmpDir;
  }

  // Create a unique per-invocation job directory to avoid collisions in nested runs.
  static std::atomic<uint64_t> s_run_counter{0};
  uint64_t                     runId  = ++s_run_counter;
  auto                         now_ns = std::chrono::high_resolution_clock::now().time_since_epoch().count();
  std::string jobDir = tmpDir + "/.ndmspc/tmp/" + std::to_string(gSystem->GetPid()) + "/run_" + std::to_string(now_ns) +
                       "_" + std::to_string(runId);
  // // Ensure the job directory exists for local paths only. Remote protocols
  // // (e.g. root://, http://) are handled by the remote filesystem and by
  // // NUtils::CreateDirectory/OpenFile, so skip local mkdir for those.
  // std::string jobDirExpanded = gSystem->ExpandPathName(jobDir.c_str());
  // bool isRemote = (jobDirExpanded.find("://") != std::string::npos) &&
  //                 (jobDirExpanded.find("file://") == std::string::npos);
  // if (!isRemote) {
  //   gSystem->MakeDirectory(jobDirExpanded.c_str());
  // }

  // Results dir: when NDMSPC_TMP_RESULTS_DIR equals NDMSPC_TMP_DIR (or is unset),
  // reuse jobDir so that localTmpFile == resultsFilename — no copy or delete needed.
  const char * resultsDirEnv = gSystem->Getenv("NDMSPC_TMP_RESULTS_DIR");
  std::string  resultsDirBase;
  if (resultsDirEnv && resultsDirEnv[0] != '\0') {
    resultsDirBase          = resultsDirEnv;
    bool resultsDirIsRemote = (resultsDirBase.find("://") != std::string::npos);
    if (!resultsDirBase.empty() && !resultsDirIsRemote && !gSystem->IsAbsoluteFileName(resultsDirBase.c_str()) &&
        !launchCwd.empty()) {
      resultsDirBase = launchCwd + "/" + resultsDirBase;
    }
  }
  const bool  sameDir    = resultsDirBase.empty() || resultsDirBase == tmpDir;
  std::string resultsDir = sameDir ? jobDir : (resultsDirBase + "/" + std::to_string(gSystem->GetPid()));

  std::string filePrefix = jobDir;
  for (size_t i = 0; i < threadDataVector.size(); ++i) {
    std::string filename = filePrefix + "/" + std::to_string(i) + "/" + storagePostfix;
    bool        rc       = threadDataVector[i].Init(i, func, beginFunc, endFunc, this, binningIn, fInput, filename,
                                                    fTreeStorage->GetTree()->GetName());
    if (!rc) {
      NLogError("Failed to initialize thread data %zu, exiting ...", i);
      return false;
    }
    threadDataVector[i].SetCfg(cfgRuntime); // Set configuration to binning point
    if (useTcp) {
      // Tell the merge step where workers will deposit their finished files.
      // When resultsDir == jobDir (NDMSPC_TMP_RESULTS_DIR unset) the paths are
      // identical so no copy or delete is needed — handled in TaskLoop.
      std::string resultsFile = resultsDir + "/" + std::to_string(i) + "/" + storagePostfix;
      threadDataVector[i].SetResultsFilename(resultsFile);
    }
  }
  size_t processedEntries = 0;
  size_t totalEntries     = 0;
  auto   start_par        = std::chrono::high_resolution_clock::now();
  auto   start_par_job    = std::chrono::high_resolution_clock::now();
  auto   task             = [&](const std::vector<int> & coords, Ndmspc::NGnThreadData & thread_obj) {
    // NLogWarning("Processing coordinates %s in thread %zu", NUtils::GetCoordsString(coords).c_str(),
    //                       thread_obj.GetAssignedIndex());
    // thread_obj.Print();
    thread_obj.Process(coords);
    processedEntries++;
    size_t nRunning = (totalEntries - processedEntries >= threadDataVector.size()) ? threadDataVector.size()
                                                                                   : totalEntries - processedEntries;
    if (runOutput)
      NUtils::ProgressBar(processedEntries, totalEntries, start_par, TString::Format("R%4zu", nRunning).Data());
  };

  std::vector<Ndmspc::NThreadData *>            processWorkers;
  std::unique_ptr<Ndmspc::NDimensionalExecutor> ipcExecutor;
  std::unordered_set<Long64_t>                  processedDefinitionIds;
  std::map<std::string, std::vector<Long64_t>>  originalDefinitionIdsMap;

  for (const auto & defName : defNames) {
    auto * def = binningIn->GetDefinition(defName, false);
    if (!def) {
      NLogError("NGnTree::Process: Binning definition '%s' not found in NGnTree !!!", defName.c_str());
      return false;
    }
    originalDefinitionIdsMap[defName] = def->GetIds();
  }

  if (useProcessIpc) {
    processWorkers.reserve(threadDataVector.size());
    for (size_t i = 0; i < threadDataVector.size(); ++i) {
      processWorkers.push_back(&threadDataVector[i]);
    }
    ipcExecutor = std::make_unique<Ndmspc::NDimensionalExecutor>(std::vector<int>{0}, std::vector<int>{0});
    // Starting the workers can fail — a TCP run with no worker connected times out — and nothing has
    // been dispatched yet, so report it as a failed run rather than letting the exception escape.
    try {
      if (useTcp) {
        const char * tcpPort           = gSystem->Getenv("NDMSPC_TCP_PORT");
        std::string  tcpEndpoint       = std::string("tcp://0.0.0.0:") + (tcpPort ? tcpPort : "5555");
        const char * resultsDirBaseEnv = gSystem->Getenv("NDMSPC_TMP_RESULTS_DIR");
        std::string  resultsDirBaseAbs;
        if (resultsDirBaseEnv && resultsDirBaseEnv[0] != '\0') {
          resultsDirBaseAbs = resultsDirBaseEnv;
          if (!gSystem->IsAbsoluteFileName(resultsDirBaseAbs.c_str()) && !launchCwd.empty()) {
            resultsDirBaseAbs = launchCwd + "/" + resultsDirBaseAbs;
          }
        }
        const char * macroParams = gSystem->Getenv("NDMSPC_MACRO_PARAMS");
        // Auto-detect the macro to send to workers: explicit SetWorkerMacro() takes
        // priority; otherwise fall back to NDMSPC_MACRO set by ndmspc-run.
        std::string workerMacro = fWorkerMacroList;
        if (workerMacro.empty()) {
          if (const char * envMacro = gSystem->Getenv("NDMSPC_MACRO")) workerMacro = envMacro;
        }
        ipcExecutor->StartProcessIpc(processWorkers, nProcesses, tcpEndpoint, resultsDir,
                                     fTreeStorage->GetTree()->GetName(), workerMacro, tmpDir,
                                     resultsDirBaseAbs.empty() ? "" : resultsDirBaseAbs, macroParams ? macroParams : "");
      }
      else {
        ipcExecutor->StartProcessIpc(processWorkers, nProcesses);
      }
    }
    catch (const std::exception & ex) {
      NLogError("NGnTree::Process: failed to start workers: %s", ex.what());
      ipcExecutor.reset();
      return false;
    }
  }

  try {
    for (auto & name : defNames) {
      auto binningDef = binningIn->GetDefinition(name);
      if (!binningDef) {
        NLogError("NGnTree::Process: Binning definition '%s' not found in NGnTree !!!", name.c_str());
        return false;
      }

      if (binningDef->GetIds().size() == 0) {
        if (runOutput) {
          NUtils::ProgressBar(0, 0, std::chrono::high_resolution_clock::now(), "", "R   0");
        }
        NLogWarning("NGnTree::Process: Binning definition '%s' has no entries, skipping ...", name.c_str());
        continue;
      }

      const std::vector<Long64_t> & originalDefinitionIds = originalDefinitionIdsMap[name];
      std::vector<Long64_t>         scheduledDefinitionIds;
      scheduledDefinitionIds.reserve(originalDefinitionIds.size());
      for (const auto id : originalDefinitionIds) {
        if (processedDefinitionIds.insert(id).second) {
          scheduledDefinitionIds.push_back(id);
        }
      }

      if (scheduledDefinitionIds.empty()) {
        if (runOutput) NUtils::ProgressBar(0, 0, std::chrono::high_resolution_clock::now(), "", "R   0");
        NLogWarning("NGnTree::Process: Binning definition '%s' has no new entries after dedup, skipping ...",
                    name.c_str());
        // Keep full definition membership even when all entries overlap with
        // previously processed definitions.
        binningDef->GetIds() = originalDefinitionIdsMap[name];
        continue;
      }

      std::vector<int> mins, maxs;
      mins.push_back(0);
      maxs.push_back(scheduledDefinitionIds.size() - 1);
      NLogDebug("NGnTree::Process: Processing with binning definition '%s' with %zu entries", name.c_str(),
                scheduledDefinitionIds.size());

      if (NLogger::GetConsoleOutput()) {
        NLogInfo("NGnTree::Process: Processing binning definition '%s' with %d tasks ...", name.c_str(), maxs[0] + 1);
      }
      else {
        NLogRun("Processing binning definition '%s' with %d tasks ...", name.c_str(), maxs[0] + 1);
      }
      start_par        = std::chrono::high_resolution_clock::now();
      processedEntries = 0;
      totalEntries     = maxs[0] + 1;
      const size_t expectedWorkers =
          useProcessIpc ? std::max<size_t>(1, std::min(nProcesses, processWorkers.size())) : threadDataVector.size();
      if (runOutput) NUtils::ProgressBar(processedEntries, totalEntries, start_par, "R   0");

      binningIn->SetCurrentDefinitionName(name);
      for (size_t i = 0; i < threadDataVector.size(); ++i) {
        threadDataVector[i].SetCurrentDefinitionName(name);
        threadDataVector[i].SyncCurrentDefinitionIds(scheduledDefinitionIds);
      }

      Ndmspc::NDimensionalExecutor executorMT(mins, maxs);

      if (!useProcessIpc) {
        // Disable ROOT's RecursiveRemove during the parallel phase.
        // Without this, concurrent threads' object deletions trigger RecursiveRemove
        // which iterates pad->fPrimitives without per-object locks → TObjLink corruption.
        Bool_t prevMustClean = gROOT->MustClean();
        gROOT->SetMustClean(kFALSE);

        // Enable batch mode during the parallel phase so that ROOT drawing calls
        // (e.g. TH1::Fit drawing the fit function via f1->Draw) are no-ops.
        // Without this, concurrent threads each trigger ROOT canvas creation ("c1"),
        // the second canvas creation deletes the first → double-free / heap corruption,
        // which then causes TPad::RecursiveRemove to crash when closing the per-thread TTree.
        Bool_t prevBatch = gROOT->IsBatch();
        gROOT->SetBatch(kTRUE);

        executorMT.ExecuteParallel<Ndmspc::NGnThreadData>(task, threadDataVector);

        // Restore both flags before flushing deferred deletes, so each object's destructor
        // properly calls gROOT->RecursiveRemove and removes itself from ROOT's global lists.
        // This prevents dangling pointers that would crash the RecursiveRemove cascade
        // triggered by TTree::~TTree when the per-thread storage files are closed below.
        // It is safe here because all worker threads have already finished.
        gROOT->SetMustClean(prevMustClean);
        gROOT->SetBatch(prevBatch);

        // Flush deferred deletes single-threaded with MustClean and batch mode restored.
        for (size_t i = 0; i < threadDataVector.size(); ++i) {
          threadDataVector[i].FlushDeferredDeletes();
        }

        for (size_t i = 0; i < threadDataVector.size(); ++i) {
          threadDataVector[i].ExecuteEndFunction();
        }
      }
      else {
        ipcExecutor->SetBounds(mins, maxs);
        bool   workerShortfallWarned = false;
        size_t acked                 = ipcExecutor->ExecuteCurrentBoundsProcessIpc(
            name, &scheduledDefinitionIds, [&](const ExecutionProgress & progress) {
              processedEntries = progress.tasksAcked;
              if (!workerShortfallWarned && progress.activeWorkers < expectedWorkers) {
                NLogWarning("NGnTree::Process: active workers below expected for '%s' (%zu/%zu)", name.c_str(),
                            progress.activeWorkers, expectedWorkers);
                workerShortfallWarned = true;
              }
              if (runOutput) {
                const size_t rDisplay = std::min(progress.tasksOutstanding, expectedWorkers);
                NUtils::ProgressBar(processedEntries, totalEntries, start_par,
                                    TString::Format("R%4zu", rDisplay).Data());
              }
            });
        processedEntries = acked;

        // Child processes update their own worker-object copies. Rebuild parent-side
        // per-worker counters from real ACK ownership reported by the IPC executor.
        const auto & workerTaskCounts = ipcExecutor->GetLastWorkerTaskCounts();
        for (size_t i = 0; i < threadDataVector.size(); ++i) {
          threadDataVector[i].SetNProcessed(0);
          auto * workerDef = threadDataVector[i].GetHnSparseBase()->GetBinning()->GetDefinition(name);
          if (workerDef) {
            workerDef->GetIds().clear();
          }
        }

        for (const auto & kv : workerTaskCounts) {
          const size_t workerIndex = kv.first;
          const size_t completed   = kv.second;
          if (workerIndex >= threadDataVector.size()) continue;
          threadDataVector[workerIndex].SetNProcessed(static_cast<Long64_t>(completed));
        }

        if (runOutput && processedEntries < totalEntries) {
          NUtils::ProgressBar(processedEntries, totalEntries, start_par, "R   0");
        }
      }

      if (!NLogger::GetConsoleOutput())
        NLogRun("Finished processing binning definition '%s'. Post-processing results ...", name.c_str());
      // Update hnsbBinningIn with the processed ids
      NLogDebug("NGnTree::Process: [BEGIN] ------------------------------------------------");
      binningIn->GetDefinition(name)->GetIds().clear();
      for (size_t i = 0; i < threadDataVector.size(); ++i) {
        NLogDebug("NGnTree::Process: -> Worker %zu processed %lld entries", i, threadDataVector[i].GetNProcessed());
      }
      if (useProcessIpc) {
        // Keep full definition membership (including overlaps) while scheduling
        // only non-overlapping ids for execution.
        binningIn->GetDefinition(name)->GetIds() = originalDefinitionIdsMap[name];
      }
      else {
        // In thread mode the worker-collected list contains only scheduled ids.
        // Restore the full source definition list so overlapping membership is preserved.
        binningIn->GetDefinition(name)->GetIds() = originalDefinitionIdsMap[name];
      }
      // Do not prune ids from other definitions.
      // Binning definitions may overlap by design, and order-dependent pruning
      // causes late definitions (e.g. b4 when added last) to lose valid entries.

      NLogDebug("NGnTree::Process: [END] ------------------------------------------------");
    }
  }
  catch (const std::exception & ex) {
    if (ipcExecutor) {
      ipcExecutor->FinishProcessIpc(/*abort=*/true);
      ipcExecutor.reset();
    }

    TString what(ex.what());
    if (what.Contains("Interrupted by user")) {
      if (gROOT) {
        gROOT->SetInterrupt(kFALSE);
      }
      NLogWarning("NGnTree::Process: Interrupted by user, stopping processing.");
    }
    else {
      NLogError("NGnTree::Process: Processing failed: %s", ex.what());
    }
    return false;
  }

  // return true; // For testing, skip merging and post-processing

  auto                                      end_par      = std::chrono::high_resolution_clock::now();
  std::chrono::duration<double, std::milli> par_duration = end_par - start_par_job;

  if (ipcExecutor) {
    try {
      ipcExecutor->FinishProcessIpc();
    }
    catch (const std::exception & ex) {
      NLogError("NGnTree::Process: Finalization failed before merge: %s", ex.what());
      return false;
    }
  }

  // For TCP mode, only merge workers that explicitly reported DONE.
  // For IPC/fork and thread modes, all indices are valid.
  const std::set<size_t> doneWorkers =
      (ipcExecutor && useTcp) ? ipcExecutor->GetLastDoneWorkerIndices() : std::set<size_t>{};
  const bool filterByDone = !doneWorkers.empty();

  if (!NLogger::GetConsoleOutput()) {
    NLogRun("NGnTree::Process: Execution completed and it took %s .",
            NUtils::FormatTime(par_duration.count() / 1000).c_str());
  }
  else {
    NLogInfo("NGnTree::Process: Execution completed and it took %s .",
             NUtils::FormatTime(par_duration.count() / 1000).c_str());
  }

  NLogInfo("NGnTree::Process: Post processing %zu results ...", threadDataVector.size());
  for (auto & data : threadDataVector) {
    if (useProcessIpc) {
      NLogTrace("NGnTree::Process: Releasing parent handle for worker %zu file without writing",
                data.GetAssignedIndex());
      // data.GetHnSparseBase()->GetStorageTree()->Close(false);
    }
    else {
      NLogTrace("NGnTree::Process: Closing file from thread %zu with write", data.GetAssignedIndex());
      data.GetHnSparseBase()->GetStorageTree()->Close(true);
    }
  }

  NLogDebug("NGnTree::Process: Merging %zu results ...", threadDataVector.size());
  if (!NLogger::GetConsoleOutput()) {
    NLogRun("NGnTree::Process: merge start (%zu workers)", threadDataVector.size());
  }
  const auto              mergeStart = std::chrono::high_resolution_clock::now();
  TList *                 mergeList  = new TList();
  Ndmspc::NGnThreadData * outputData = new Ndmspc::NGnThreadData();
  outputData->Init(0, func, nullptr, nullptr, this, binningIn);
  outputData->SetCfg(cfgRuntime);

  for (auto & data : threadDataVector) {
    // Always trust actual processed-count first.
    // Some late-join/finish-ordering paths can make the registered-worker set
    // incomplete even though a worker processed tasks.
    if (filterByDone && doneWorkers.find(data.GetAssignedIndex()) == doneWorkers.end()) {
      NLogInfo("NGnTree::Process: Skipping worker %zu — did not report DONE", data.GetAssignedIndex());
      continue;
    }
    if (data.GetNProcessed() == 0) {
      NLogInfo("NGnTree::Process: Skipping worker %zu — processed 0 tasks", data.GetAssignedIndex());
      continue;
    }
    NLogTrace("NGnTree::Process: Adding thread data %zu to merge list ...", data.GetAssignedIndex());
    mergeList->Add(&data);
  }

  Long64_t  nmerged  = 0;
  NGnTree * mergedNg = nullptr;
  // Optionally enable a fast copy/open path when exactly one worker contributed.
  // This unstable feature is OFF by default. Set `NDMSPC_SINGLE_WORKER_FAST_MERGE`
  // to `1|true|yes|on` to enable.
  const bool allowFast = []() {
    const char * env = gSystem->Getenv("NDMSPC_SINGLE_WORKER_FAST_MERGE");
    if (!env || env[0] == '\0') return false; // default: disabled
    return NUtils::ParseBoolEnv(env);
  }();

  if (mergeList->GetEntries() == 1 && allowFast && binningIn->GetDefinitions().size() == 1) {
    auto * only = dynamic_cast<Ndmspc::NGnThreadData *>(mergeList->First());
    if (!only) {
      NLogError("NGnTree::Process: Unexpected merge list entry type");
      delete mergeList;
      delete outputData;
      return false;
    }
    const std::string srcFile   = only->GetResultsFilename().empty()
                                      ? only->GetHnSparseBase()->GetStorageTree()->GetFileName()
                                      : only->GetResultsFilename();
    const std::string finalFile = (mergedNg ? mergedNg->GetStorageTree()->GetFileName()
                                            : outputData->GetHnSparseBase()->GetStorageTree()->GetFileName());

    if (srcFile != finalFile) {
      // Use NUtils::Cp which will create directories as needed and support
      // ROOT-aware URIs; returns 0 on success.
      if (!Ndmspc::NUtils::Cp(srcFile, finalFile, kFALSE)) {
        NLogError("NGnTree::Process: Failed to copy single-worker result from '%s' to '%s' using NUtils::Cp",
                  srcFile.c_str(), finalFile.c_str());
        delete mergeList;
        delete outputData;
        return false;
      }
    }

    // Open the copied final file as the merged NGnTree
    mergedNg = NGnTree::Open(finalFile);
    if (!mergedNg) {
      NLogError("NGnTree::Process: Failed to open merged file '%s' after copy", finalFile.c_str());
      delete mergeList;
      delete outputData;
      return false;
    }
    nmerged             = 1;
    const auto mergeEnd = std::chrono::high_resolution_clock::now();
    if (!NLogger::GetConsoleOutput()) {
      const auto mergeSec = std::chrono::duration_cast<std::chrono::duration<double>>(mergeEnd - mergeStart).count();
      NLogRun("NGnTree::Process: merge done (%lld outputs, %.2f s)", nmerged, mergeSec);
    }
  }
  else {
    Long64_t tmpMerged  = outputData->Merge(mergeList);
    nmerged             = tmpMerged;
    const auto mergeEnd = std::chrono::high_resolution_clock::now();
    if (!NLogger::GetConsoleOutput()) {
      const auto mergeSec = std::chrono::duration_cast<std::chrono::duration<double>>(mergeEnd - mergeStart).count();
      NLogRun("NGnTree::Process: merge done (%lld outputs, %.2f s)", nmerged, mergeSec);
    }
  }
  if (nmerged <= 0) {
    NLogError("NGnTree::Process: Failed to merge thread data, exiting ...");
    delete mergeList;
    if (mergedNg) delete mergedNg;
    delete outputData;
    return false;
  }
  NLogInfo("NGnTree::Process: Merged %lld outputs successfully", nmerged);
  if (mergedNg) {
    // Transfer pointers from the opened NGnTree into this instance.
    // Do NOT call mergedNg->Close(true) here: Close() will delete/close
    // internal TFile objects owned by the storage tree and can leave
    // dangling pointers if we keep a direct reference. Instead, take
    // ownership of the storage tree and related structures and delete
    // the temporary NGnTree wrapper.
    fTreeStorage = mergedNg->GetStorageTree();
    fOutputs     = mergedNg->GetOutputs();
    fBinning     = mergedNg->GetBinning(); // Update binning to the merged one
    fParameters  = mergedNg->GetParameters();
    // We now own the storage tree referenced by fTreeStorage. Ensure the
    // destructor will free it once (avoid double-delete).
    fOwnsTreeStorage = true;
    // Binning and outputs are owned by the file; keep ownership flags as-is
    // (do not claim ownership of binning here).
    fOwnsBinning = false;
    // Remove temporary NGnTree wrapper without closing underlying storage
    // (its destructor won't delete the storage tree because Open() sets
    // ownership to false).
    delete mergedNg;
    mergedNg = nullptr;
  }
  else {
    fTreeStorage = outputData->GetHnSparseBase()->GetStorageTree();
    fOutputs     = outputData->GetHnSparseBase()->GetOutputs();
    fBinning     = outputData->GetHnSparseBase()->GetBinning(); // Update binning to the merged one
    fParameters  = outputData->GetHnSparseBase()->GetParameters();
    // Close the final output file
    outputData->GetHnSparseBase()->Close(true);
  }
  {
    Long_t            id        = 0;
    Long64_t          size      = 0;
    Long_t            flags     = 0;
    Long_t            modtime   = 0;
    const std::string finalFile = outputData->GetHnSparseBase()->GetStorageTree()->GetFileName();
    if (gSystem->GetPathInfo(finalFile.c_str(), &id, &size, &flags, &modtime) == 0) {

      if (NLogger::GetConsoleOutput()) {
        NLogInfo("NGnTree::Process: Final output '%s' size: %s (%lld bytes)", finalFile.c_str(),
                 NUtils::FormatBytes(size).c_str(), size);
      }
      else {
        NLogRun("NGnTree::Process: Final output '%s' size: %s (%lld bytes)", finalFile.c_str(),
                NUtils::FormatBytes(size).c_str(), size);
      }
    }
    else {
      if (NLogger::GetConsoleOutput()) {
        NLogError("NGnTree::Process: Final output '%s' not found after close", finalFile.c_str());
      }
      else {
        NLogRun("NGnTree::Process: Error: Final output '%s' not found after close", finalFile.c_str());
      }
    }
  }

  if (NLogger::GetConsoleOutput()) {
    NLogInfo("NGnTree::Process: cleanup start (%s)", jobDir.c_str());
  }
  const auto cleanupStart = std::chrono::high_resolution_clock::now();
  gSystem->Exec(TString::Format("rm -fr %s", jobDir.c_str()));
  const auto cleanupEnd = std::chrono::high_resolution_clock::now();
  if (!NLogger::GetConsoleOutput()) {
    const auto cleanupSec =
        std::chrono::duration_cast<std::chrono::duration<double>>(cleanupEnd - cleanupStart).count();
    NLogRun("NGnTree::Process: cleanup done (%.2f s)", cleanupSec);
  }
  else {
    const auto cleanupSec =
        std::chrono::duration_cast<std::chrono::duration<double>>(cleanupEnd - cleanupStart).count();
    NLogInfo("NGnTree::Process: cleanup done (%.2f s)", cleanupSec);
  }

  Close(false);           // Close without writing since the merged file is already closed
  gROOT->SetBatch(batch); // Restore ROOT batch mode
  return true;
}

TList * NGnTree::GetOutput(std::string name)
{
  ///
  /// Get output list for the given binning definition name
  ///

  if (name.empty()) {
    name = fBinning->GetCurrentDefinitionName();
  }
  if (fOutputs.find(name) == fOutputs.end()) {
    fOutputs[name] = new TList();
    fOutputs[name]->SetName(name.c_str());
  }
  return fOutputs[name];
}

NGnTree * NGnTree::Open(const std::string & filename, const std::string & branches, const std::string & treename)
{
  ///
  /// Open NGnTree from file
  ///

  NLogDebug("Opening '%s' with branches='%s' and treename='%s' ...", filename.c_str(), branches.c_str(),
            treename.c_str());

  TFile * file = NUtils::OpenFile(filename);
  if (!file) {
    NLogError("NGnTree::Open: Cannot open file '%s'", filename.c_str());
    return nullptr;
  }

  TTree * tree = (TTree *)file->Get(treename.c_str());
  if (!tree) {
    NLogError("NGnTree::Open: Cannot get tree '%s' from file '%s'", treename.c_str(), filename.c_str());
    return nullptr;
  }

  return Open(tree, branches, file);
}

NGnTree * NGnTree::Open(TTree * tree, const std::string & branches, TFile * file)
{
  ///
  /// Open NGnTree from existing tree
  ///

  NBinning * hnstBinning = (NBinning *)tree->GetUserInfo()->At(0);
  if (!hnstBinning) {
    NLogError("NGnTree::Open: Cannot get binning from tree '%s'", tree->GetName());
    return nullptr;
  }
  NStorageTree * hnstStorageTree = (NStorageTree *)tree->GetUserInfo()->At(1);
  if (!hnstStorageTree) {
    NLogError("NGnTree::Open: Cannot get tree storage info from tree '%s'", tree->GetName());
    return nullptr;
  }

  std::map<std::string, TList *> outputs;
  TDirectory *                   dir = nullptr;
  if (file) {
    dir    = (TDirectory *)file->Get("outputs");
    auto l = dir->GetListOfKeys();
    for (auto kv : *l) {
      TObject * obj = dir->Get(kv->GetName());
      if (!obj) continue;
      TList * l = dynamic_cast<TList *>(obj);
      if (!l) continue;
      outputs[l->GetName()] = l;
      NLogDebug("Imported output list for binning '%s' with %d object(s) from file '%s'", l->GetName(), l->GetEntries(),
                file->GetName());
    }
  }
  // TDirectory * dir = (TDirectory *)tree->GetUserInfo()->FindObject("outputs");
  // if (dir) {
  //   dir->Print();
  // }

  NGnTree * ngnt = new NGnTree(hnstBinning, hnstStorageTree);

  if (!hnstStorageTree->SetFileTree(file, tree)) return nullptr;
  // if (!ngnt->InitBinnings({})) return nullptr;
  // ngnt->Print();
  // Get list of branches
  std::vector<std::string> enabledBranches;
  if (!branches.empty()) {
    enabledBranches = Ndmspc::NUtils::Tokenize(branches, ',');
    NLogTrace("NGnTree::Open: Enabled branches: %s", NUtils::GetCoordsString(enabledBranches, -1).c_str());
    hnstStorageTree->SetEnabledBranches(enabledBranches);
  }
  else {
    // loop over all branches and set address
    for (auto & kv : hnstStorageTree->GetBranchesMap()) {
      NLogTrace("NGnTree::Open: Enabled branches: %s", kv.first.c_str());
    }
  }
  // Set all branches to be read
  hnstStorageTree->SetBranchAddresses();
  ngnt->SetOutputs(outputs);

  NGnNavigator * nav = new NGnNavigator();
  nav->SetGnTree(ngnt);
  ngnt->SetNavigator(nav);

  return ngnt;
}

void NGnTree::SetNavigator(NGnNavigator * navigator)
{
  ///
  /// Set navigator
  ///

  if (fNavigator) {
    NLogTrace("NGnTree::SetNavigator: Replacing existing navigator ...");
    SafeDelete(fNavigator);
  }

  fNavigator = navigator;
}

bool NGnTree::Close(bool write)
{
  ///
  /// Close the storage tree
  ///

  if (!fTreeStorage) {
    NLogError("NGnTree::Close: Storage tree is not initialized in NGnTree !!!");
    return false;
  }

  return fTreeStorage->Close(write, fOutputs);
}

Int_t NGnTree::GetEntry(Long64_t entry, bool checkBinningDef)
{
  ///
  /// Get entry
  ///
  if (!fTreeStorage) {
    NLogError("NGnTree::GetEntry: Storage tree is not initialized in NGnTree !!!");
    return -1;
  }

  int bytes =
      fTreeStorage->GetEntry(entry, fBinning->GetPoint(0, fBinning->GetCurrentDefinitionName()), checkBinningDef);
  if (fTreeStorage->GetBranch("_params")) fParameters = (NParameters *)fTreeStorage->GetBranch("_params")->GetObject();
  return bytes;
}
Int_t NGnTree::GetEntry(std::vector<std::vector<int>> /*range*/, bool checkBinningDef)
{
  ///
  /// Get entry by range
  ///

  return GetEntry(0, checkBinningDef);
}

void NGnTree::Play(int timeout, std::string binning, std::vector<int> outputPointIds,
                   std::vector<std::vector<int>> ranges, Option_t * option)
{
  ///
  /// Play the tree
  ///
  TString opt = option;
  opt.ToUpper();

  std::string annimationTempDir =
      TString::Format("%s/.ndmspc/animation/%d", gSystem->Getenv("HOME"), gSystem->GetPid()).Data();
  gSystem->Exec(TString::Format("mkdir -p %s", annimationTempDir.c_str()));

  if (binning.empty()) {
    binning = fBinning->GetCurrentDefinitionName();
  }

  NBinningDef * binningDef = fBinning->GetDefinition(binning);
  if (!binningDef) {
    NLogError("NGnTree::Play: Binning definition '%s' not found in NGnTree !!!", binning.c_str());
    NLogError("Available binning definitions:");
    for (auto & name : fBinning->GetDefinitionNames()) {
      if (name == fBinning->GetCurrentDefinitionName())
        NLogError(" [*] %s", name.c_str());
      else
        NLogError(" [ ] %s", name.c_str());
    }
    return;
  }

  THnSparse * bdContent = (THnSparse *)binningDef->GetContent()->Clone();

  std::string bdContentName = TString::Format("bdContent_%s", binning.c_str()).Data();
  // Set axis ranges if provided
  if (!ranges.empty()) NUtils::SetAxisRanges(bdContent, ranges, false, true);

  Long64_t                                        linBin = 0;
  std::unique_ptr<ROOT::Internal::THnBaseBinIter> iter{bdContent->CreateIter(true /*use axis range*/)};
  std::vector<Long64_t>                           ids;
  // std::vector<Long64_t> ids = binningDef->GetIds();
  while ((linBin = iter->Next()) >= 0) {
    // NLogDebug("Original content bin %lld: %f", linBin, bdContentOrig->GetBinContent(linBin));
    ids.push_back(linBin);
  }
  if (ids.empty()) {
    NLogWarning("NGnTree::Play: No entries found in binning definition '%s' !!!", binning.c_str());
    return;
  }
  // return;

  TCanvas * c1 = nullptr;

  c1 = (TCanvas *)gROOT->GetListOfCanvases()->FindObject("c1");
  if (c1 == nullptr) c1 = new TCanvas("c1", "NGnTree::Play", 800, 600);
  c1->Clear();
  c1->cd();
  c1->DivideSquare(outputPointIds.size() > 0 ? outputPointIds.size() + 1 : 1);
  gSystem->ProcessEvents();

  binningDef->Print();
  bdContent->Reset();

  // loop over all ids and print them
  for (auto id : ids) {
    // for (int id = 0; id < GetEntries(); id++) {
    GetEntry(id);
    fBinning->GetPoint()->Print();
    TList * l = (TList *)fTreeStorage->GetBranch("_outputPoint")->GetObject();
    if (!l || l->IsEmpty()) {
      NLogWarning("NGnTree::Play: No 'outputPoint' for entry %lld !!!", id);
      continue;
    }
    else {
      // NLogInfo("Output for entry %lld:", id);
      // l->Print(opt.Data());

      if (outputPointIds.empty()) {
        outputPointIds.resize(l->GetEntries());
        for (int i = 0; i < l->GetEntries(); i++) {
          outputPointIds[i] = i;
        }
      }
      int n = outputPointIds.size();

      Double_t v = 1.0;
      for (int i = 0; i < n; i++) {
        // NLogDebug("Drawing output object id %d (list index %d) on pad %d", outputPointIds[i], i, i + 1);

        c1->cd(i + 2);
        TObject * obj = l->At(outputPointIds[i]);
        if (obj) {
          if (obj->InheritsFrom(TH1::Class())) {
            TH1 * h = (TH1 *)obj;
            h->SetDirectory(nullptr);
            // Draw a clone to avoid transferring ownership or modifying
            // the original object stored in the TList (can cause
            // TPad/TList removal during drawing and lead to crashes).
            TH1 * hclone = (TH1 *)h->Clone();
            if (hclone) {
              hclone->SetDirectory(nullptr);
              hclone->Draw();
            }
          }
          // obj->Print();
        }
        if (obj->InheritsFrom(TH1::Class()) && i == 0) {
          TH1 * h = (TH1 *)obj;
          v       = h->GetMean();
          NLogDebug("Mean value from histogram [%s]: %f", h->GetName(), v);
        }
      }
      bdContent->SetBinContent(fBinning->GetPoint()->GetStorageCoords(), 1);
      c1->cd(1);
      TH1 * bdProj = (TH1 *)gROOT->FindObjectAny("bdProj");
      if (bdProj) {
        delete bdProj;
        bdProj = nullptr;
      }
      if (bdContent->GetNdimensions() == 1) {
        bdProj = bdContent->Projection(0, "O");
      }
      else if (bdContent->GetNdimensions() == 2) {
        bdProj = bdContent->Projection(0, 1, "O");
      }
      else if (bdContent->GetNdimensions() == 3) {
        bdProj = bdContent->Projection(0, 1, 2, "O");
      }
      else {
        NLogError("NGnTree::Play: Cannot project THnSparse with %d dimensions", bdContent->GetNdimensions());
      }
      if (bdProj) {
        bdProj->SetName("bdProj");
        bdProj->SetTitle(TString::Format("Binning '%s' content projection", binning.c_str()).Data());
        bdProj->SetMinimum(0);
        // bdProj->SetDirectory(nullptr);
        bdProj->Draw("colz");
        // c1->ModifiedUpdate();
      }
    }
    if (c1) {
      c1->ModifiedUpdate();
      c1->SaveAs(TString::Format("%s/ndmspc_play_%06lld.png", annimationTempDir.c_str(), bdContent->GetNbins()).Data());
    }
    gSystem->ProcessEvents();
    if (timeout > 0) gSystem->Sleep(timeout);
    NLogInfo("%d", id);
  }

  NLogInfo("Creating animation gif from %s/ndmspc_play_*.png ...", annimationTempDir.c_str());
  gSystem->Exec(
      TString::Format("magick -delay 20 -loop 0 %s/ndmspc_play_*.png ndmspc_play.gif", annimationTempDir.c_str()));
  gSystem->Exec(TString::Format("rm -fr %s", annimationTempDir.c_str()));
  NLogInfo("Animation saved to ndmspc_play.gif");

  delete bdContent;
}

// TList * NGnTree::Projection(const json & cfg, std::string binningName)
// {
//   ///
//   /// Project THnSparse objects from the output lists based on configuration
//   ///

//   // SetInput(); // Set input to selfp
//   SetInput(Ndmspc::NGnTree::Open(fTreeStorage->GetFileName()));
//   Ndmspc::NGnProcessFuncPtr processFunc = [](Ndmspc::NBinningPoint * point, TList * output, TList * /*outputPoint*/,
//                                              int /*threadId*/) {
//     // NLogInfo("Thread ID: %d", threadId);
//     point->Print();
//     json cfg = point->GetCfg();

//     NLogRun("Processing THnSparse projection with configuration: %s", cfg.dump().c_str());

//     Ndmspc::NGnTree * ngntIn = point->GetInput();
//     // ngntIn->Print();
//     // ngntIn->GetEntry(0);
//     ngntIn->GetEntry(point->GetEntryNumber());

//     // loop over all cfg["objects"]
//     for (auto & [objName, objCfg] : cfg["objects"].items()) {
//       NLogInfo("Processing object '%s' ...", objName.c_str());

//       THnSparse * hns = (THnSparse *)(ngntIn->GetStorageTree()->GetBranchObject(objName));
//       if (hns == nullptr) {
//         NLogError("NGnTree::Projection: THnSparse 'hns' not found in storage tree !!!");
//         return;
//       }
//       // hns->Print("all");
//       // loop over cfg["objects"][objName] array of projection dimension names
//       for (size_t i = 0; i < objCfg.size(); i++) {

//         NLogInfo("Processing projection %zu for object '%s' ...", i, objName.c_str());
//         std::vector<int>         dims;
//         std::vector<std::string> dimNames = cfg["objects"][objName][i].get<std::vector<std::string>>();
//         for (const auto & dimName : dimNames) {
//           NLogDebug("Looking for dimension name '%s' in THnSparse ...", dimName.c_str());
//           int dim = -1;
//           for (int i = 0; i < hns->GetNdimensions(); i++) {
//             if (dimName == hns->GetAxis(i)->GetName()) {
//               dim = i;
//               break;
//             }
//           }
//           if (dim >= 0)
//             dims.push_back(dim);
//           else {
//             NLogError("NGnTree::Projection: Dimension name '%s' not found in THnSparse !!!", dimName.c_str());
//           }
//         }
//         // Print dims
//         NLogInfo("Projecting THnSparse on dimensions: %s", NUtils::GetCoordsString(dims, -1).c_str());
//         TH1 * hPrev = (TH1 *)output->At(i);
//         TH1 * hProj = NUtils::ProjectTHnSparse(hns, dims, "O");
//         hProj->SetName(TString::Format("%s_proj_%s", objName.c_str(), NUtils::Join(dims, '_').c_str()).Data());
//         if (hPrev) {
//           hPrev->Add(hProj);
//         }
//         else {
//           output->Add(hProj);
//         }
//       }
//     }
//     output->Print();
//   };

//   // NBinningDef *                 binningDef = fInput->GetBinning()->GetDefinition(binningName,true);
//   NBinningDef * binningDef = GetBinning()->GetDefinition(binningName,true);
//   THnSparse *   hnsIn      = binningDef->GetContent();
//   // std::vector<std::vector<int>> ranges{{0, 2, 2}, {2, 1, 1}};
//   std::vector<std::vector<int>> ranges = cfg["ranges"].get<std::vector<std::vector<int>>>();
//   NUtils::SetAxisRanges(hnsIn, ranges); // Set the ranges for the axes
//   Long64_t                                        linBin = 0;
//   std::unique_ptr<ROOT::Internal::THnBaseBinIter> iter{hnsIn->CreateIter(true /*use axis range*/)};
//   std::vector<Long64_t>                           ids;
//   // std::vector<Long64_t> ids = binningDef->GetIds();
//   while ((linBin = iter->Next()) >= 0) {
//     ids.push_back(linBin);
//   }
//   if (ids.empty()) {
//     NLogWarning("NGnTree::Projection: No entries found in binning definition '%s' !!!", binningDef->GetName());
//     binningDef->RefreshIdsFromContent();
//     return nullptr;
//   }

//   binningDef->GetIds() = ids;

//   // NUtils::SetAxisRanges(, std::vector<std::vector<int>> ranges)
//   Process(processFunc, cfg);

//   // Refresh binning definition ids from content after processing
//   binningDef->RefreshIdsFromContent();

//   // GetInput()->Close(false);
//   return GetOutput(fBinning->GetCurrentDefinitionName());

//   // Close(false);
// }

NGnNavigator * NGnTree::Reshape(std::string binningName, std::vector<std::vector<int>> levels, int level,
                                std::map<int, std::vector<int>> ranges, std::map<int, std::vector<int>> rangesBase)
{
  ///
  /// Reshape the navigator
  ///

  NGnNavigator navigator;
  navigator.SetGnTree(this);

  return navigator.Reshape(binningName, levels, level, ranges, rangesBase);
}

std::string NGnTree::ExportResourceStatistics(std::string binningName)
{
  ///
  /// Export the resource_monitor THnSparse for the given binning into a
  /// temporary NGnTree file and return the filename.  Repeated calls with the
  /// same state return the cached filename without re-importing.
  ///

  if (binningName.empty()) {
    binningName = fBinning->GetCurrentDefinitionName();
  }

  THnSparse * hns = (THnSparse *)fOutputs[binningName]->FindObject("resource_monitor");
  if (!hns) {
    NLogError("NGnTree::ExportResourceStatistics: Resource monitor THnSparse not found in outputs for binning '%s' !!!",
              binningName.c_str());
    return {};
  }
  hns->Print("all");

  // Cache: repeated calls with the same tree/binning/hns state reuse the file.
  static std::map<std::string, std::string> sResourceNavImportCache;
  const std::string                         cacheKey =
      TString::Format("%p|%s|%p|%.0f", (void *)this, binningName.c_str(), (void *)hns, hns->GetEntries()).Data();

  auto it = sResourceNavImportCache.find(cacheKey);
  if (it != sResourceNavImportCache.end() && NUtils::AccessPathName(it->second)) {
    NLogTrace("NGnTree::ExportResourceStatistics: Reusing cached export '%s'", it->second.c_str());
    return it->second;
  }

  std::string tmpOut = "/tmp/hnst_imported_for_drawing_" + std::to_string(gSystem->GetPid()) + "_" +
                       std::to_string(static_cast<long long>(gSystem->Now())) + ".root";

  auto ngnt = new NGnTree(hns, "stat", tmpOut);
  if (ngnt->IsZombie()) {
    NLogError("NGnTree::ExportResourceStatistics: Failed to import resource monitor THnSparse !!!");
    delete ngnt;
    return {};
  }
  delete ngnt;

  sResourceNavImportCache[cacheKey] = tmpOut;
  NLogTrace("NGnTree::ExportResourceStatistics: Exported to '%s'", tmpOut.c_str());
  return tmpOut;
}

NGnNavigator * NGnTree::GetResourceStatisticsNavigator(std::string binningName, std::vector<std::vector<int>> levels,
                                                       int level, std::map<int, std::vector<int>> ranges,
                                                       std::map<int, std::vector<int>> rangesBase)
{
  ///
  /// Get resource statistics navigator
  ///

  const std::string tmpOut = ExportResourceStatistics(binningName);
  if (tmpOut.empty()) return nullptr;

  auto ngnt2 = NGnTree::Open(tmpOut);
  if (!ngnt2) {
    NLogError("NGnTree::GetResourceStatisticsNavigator: Failed to open exported file '%s'", tmpOut.c_str());
    return nullptr;
  }
  return ngnt2->Reshape("default", levels, level, ranges, rangesBase);
}

NParameterRanges * NGnTree::GetParameterRanges() const
{
  ///
  /// Get the parameter ranges recorded beside this tree
  ///

  if (fTreeStorage == nullptr) return nullptr;
  return fTreeStorage->GetParameterRanges();
}

bool NGnTree::InitParameters(const std::vector<std::string> & paramNames)
{
  ///
  /// Initialize parameters
  ///

  if (fParameters) {
    NLogTrace("NGnTree::InitParameters: Replacing existing parameters ...");
    delete fParameters;
  }

  if (paramNames.empty()) {
    NLogTrace("NGnTree::InitParameters: No parameter names provided, skipping ...");
    return false;
  }

  fParameters = new NParameters(paramNames, "results", "Results");

  return true;
}

namespace {

/// \brief Build the in-file object path by prepending an optional directory.
std::string NormalizeObjectPath(const std::string & directory, const std::string & objectName)
{
  ///
  /// Prepend a (normalized) directory inside the ROOT file before the object name
  ///

  std::string d = directory;
  while (!d.empty() && d.front() == '/') d.erase(d.begin());
  while (!d.empty() && d.back() == '/') d.pop_back();
  if (d.empty()) return objectName;
  return d + "/" + objectName;
}

/// \brief Check that two THnSparse objects have identical binnings.
bool HaveSameBinning(THnSparse * a, THnSparse * b)
{
  ///
  /// Make sure THnSparse objects share the same dimensions, axis names, binning and labels
  ///

  if (a == nullptr || b == nullptr) return false;
  if (a->GetNdimensions() != b->GetNdimensions()) {
    NLogError("NGnTree::Import: THnSparse '%s' (%d dims) and '%s' (%d dims) have different dimensions !!!",
              a->GetName(), a->GetNdimensions(), b->GetName(), b->GetNdimensions());
    return false;
  }
  for (int i = 0; i < a->GetNdimensions(); i++) {
    TAxis * aa = a->GetAxis(i);
    TAxis * ba = b->GetAxis(i);
    if (std::string(aa->GetName()) != std::string(ba->GetName()) || aa->GetNbins() != ba->GetNbins() ||
        std::abs(aa->GetXmin() - ba->GetXmin()) > 1e-9 || std::abs(aa->GetXmax() - ba->GetXmax()) > 1e-9) {
      NLogError("NGnTree::Import: Axis %d ('%s') binning differs between THnSparse '%s' and '%s' !!!", i,
                aa->GetName(), a->GetName(), b->GetName());
      return false;
    }
    if (aa->IsAlphanumeric()) {
      for (int bin = 1; bin <= aa->GetNbins(); bin++) {
        if (std::string(aa->GetBinLabel(bin)) != std::string(ba->GetBinLabel(bin))) {
          NLogError("NGnTree::Import: Axis %d ('%s') bin labels differ between THnSparse '%s' and '%s' !!!", i,
                    aa->GetName(), a->GetName(), b->GetName());
          return false;
        }
      }
    }
  }
  return true;
}

/// \brief Create an NGnTree file from THnSparse object(s) stored in a ROOT file.
NGnTree * ImportTHnSparseObjects(const std::string & inFile, const std::string & directory,
                                 std::vector<std::string> paramNames, json cfg)
{
  ///
  /// Import THnSparse object(s) as NGnTree and project them per bin
  ///

  // A **parameter-axis** import takes the tree's axes from the object itself: one axis (the one whose bin
  // labels name the parameters) is held out, and every other axis is a dimension of the tree. The list
  // then need not be given, and an entry may be a `{name, mode, format, sufix}` object — the shape
  // `BuildObjectPath` reads to locate a per-bin object (see `retrieveObjects` below).
  const std::string parameterAxis = cfg.value("parameterAxis", std::string());

  if (!cfg.contains("objects") || !cfg["objects"].is_array() || cfg["objects"].empty()) {
    NLogError("NGnTree::Import: 'objects' must be a non-empty array in the configuration !!!");
    return nullptr;
  }
  if ((!cfg.contains("axes") || !cfg["axes"].is_array() || cfg["axes"].empty()) && parameterAxis.empty()) {
    NLogError("NGnTree::Import: 'axes' must be a non-empty array in the configuration !!!");
    return nullptr;
  }
  std::vector<std::string> axisNames;
  if (cfg.contains("axes") && cfg["axes"].is_array()) {
    for (const auto & entry : cfg["axes"]) {
      if (entry.is_string()) {
        axisNames.push_back(entry.get<std::string>());
      }
      else if (entry.is_object() && entry.contains("name") && entry["name"].is_string()) {
        axisNames.push_back(entry["name"].get<std::string>());
      }
      else {
        NLogError("NGnTree::Import: Invalid entry in 'axes': %s !!!", entry.dump().c_str());
        return nullptr;
      }
    }
  }

  // Parse the object list (either bare names or {name,type} objects), default type THnSparse
  std::vector<std::pair<std::string, std::string>> objectSpecs;
  for (const auto & obj : cfg["objects"]) {
    if (obj.is_string()) {
      objectSpecs.emplace_back(obj.get<std::string>(), "THnSparse");
    }
    else if (obj.is_object() && obj.contains("name") && obj["name"].is_string()) {
      objectSpecs.emplace_back(obj["name"].get<std::string>(), obj.value("type", std::string("THnSparse")));
    }
    else {
      NLogError("NGnTree::Import: Invalid entry in 'objects': %s !!!", obj.dump().c_str());
      return nullptr;
    }
  }

  TFile * f = NUtils::OpenFile(inFile, "READ");
  if (!f || f->IsZombie()) {
    NLogError("NGnTree::Import: Cannot open input file '%s' !!!", inFile.c_str());
    return nullptr;
  }

  // Resolve and validate all objects: same type and same binning
  THnSparse * first = nullptr;
  for (const auto & [name, type] : objectSpecs) {
    std::string objPath = NormalizeObjectPath(directory, name);
    TObject *   obj     = f->Get(objPath.c_str());
    if (obj == nullptr) {
      NLogError("NGnTree::Import: Object '%s' not found in file '%s' !!!", objPath.c_str(), inFile.c_str());
      f->Close();
      delete f;
      return nullptr;
    }
    if (!obj->InheritsFrom("THnSparse") || (!type.empty() && !obj->InheritsFrom(type.c_str()))) {
      NLogError("NGnTree::Import: Object '%s' is a '%s' and does not match expected type '%s' !!!", objPath.c_str(),
                obj->ClassName(), type.c_str());
      f->Close();
      delete f;
      return nullptr;
    }
    THnSparse * hns = (THnSparse *)obj;
    if (first == nullptr) {
      first = hns;
    }
    else if (!first->InheritsFrom(hns->ClassName()) || !hns->InheritsFrom(first->ClassName())) {
      NLogError("NGnTree::Import: Objects '%s' ('%s') and '%s' ('%s') are not the same type !!!", first->GetName(),
                first->ClassName(), hns->GetName(), hns->ClassName());
      f->Close();
      delete f;
      return nullptr;
    }
    else if (!HaveSameBinning(first, hns)) {
      f->Close();
      delete f;
      return nullptr;
    }
  }

  // The **parameter axis**: its bin labels are the parameter names, and it is not a dimension of the tree.
  // It is also not a fragment of the object path (there is no bin range for it to name), so it leaves the
  // axes the points see as well.
  int parameterAxisIdx = -1;
  if (!parameterAxis.empty()) {
    for (int i = 0; i < first->GetNdimensions(); i++) {
      if (parameterAxis == first->GetAxis(i)->GetName()) {
        parameterAxisIdx = i;
        break;
      }
    }
    if (parameterAxisIdx < 0) {
      NLogError("NGnTree::Import: Parameter axis '%s' not found in THnSparse '%s' !!!", parameterAxis.c_str(),
                first->GetName());
      f->Close();
      delete f;
      return nullptr;
    }
    TAxis * paramAxis = first->GetAxis(parameterAxisIdx);
    if (paramAxis == nullptr || !paramAxis->IsAlphanumeric()) {
      NLogError("NGnTree::Import: Parameter axis '%s' in THnSparse '%s' carries no bin labels !!!",
                parameterAxis.c_str(), first->GetName());
      f->Close();
      delete f;
      return nullptr;
    }

    // The parameter names are the axis' own bin labels, in bin order — what the macro hands over by
    // naming the axis.
    if (paramNames.empty()) {
      for (int bin = 1; bin <= paramAxis->GetNbins(); bin++) {
        paramNames.push_back(paramAxis->GetBinLabel(bin));
      }
    }

    // The tree's axes are every dimension except the parameter one, in the **object's own order** (that is
    // what the tree reads as); `cfg["axes"]` only says how the path of a per-bin object is spelled, so the
    // two are independent. Entries stay as they came (a string, or an object carrying the path template),
    // because `BuildObjectPath` reads them per bin.
    axisNames.clear();
    for (int i = 0; i < first->GetNdimensions(); i++) {
      if (i == parameterAxisIdx) continue;
      TAxis * axis = first->GetAxis(i);
      if (axis == nullptr || axis->GetName() == nullptr) continue;
      axisNames.push_back(axis->GetName());
    }
    if (axisNames.empty()) {
      NLogError("NGnTree::Import: Parameter-axis import needs at least one other axis in THnSparse '%s' !!!",
                first->GetName());
      f->Close();
      delete f;
      return nullptr;
    }

    json pathAxes = json::array();
    if (cfg.contains("axes") && cfg["axes"].is_array()) {
      for (const auto & entry : cfg["axes"]) {
        const std::string name = entry.is_string() ? entry.get<std::string>() : entry.value("name", std::string());
        if (name == parameterAxis) continue;
        pathAxes.push_back(entry);
      }
    }
    cfg["axes"] = pathAxes;
  }

  // Build NGnTree axes from the first object, remembering the mapping to the input axes
  TObjArray *      axes = new TObjArray();
  std::vector<int> axesOrder;
  for (const auto & axisName : axisNames) {
    int idx = -1;
    for (int i = 0; i < first->GetNdimensions(); i++) {
      if (axisName == first->GetAxis(i)->GetName()) {
        idx = i;
        break;
      }
    }
    if (idx < 0) {
      NLogError("NGnTree::Import: Axis '%s' not found in THnSparse '%s' !!!", axisName.c_str(), first->GetName());
      delete axes;
      f->Close();
      delete f;
      return nullptr;
    }
    TAxis * axisIn = first->GetAxis(idx);
    TAxis * axis   = (TAxis *)axisIn->Clone();
    if (axisIn->IsAlphanumeric()) {
      for (int bin = 1; bin <= axisIn->GetNbins(); bin++) {
        axis->SetBinLabel(bin, axisIn->GetBinLabel(bin));
      }
    }
    // Axis title: imported from the THnSparse axis (Clone copies it), overridable via cfg["titles"]
    if (cfg.contains("titles") && cfg["titles"].is_object() && cfg["titles"].contains(axisName) &&
        cfg["titles"][axisName].is_string()) {
      axis->SetTitle(cfg["titles"][axisName].get<std::string>().c_str());
    }
    axes->Add(axis);
    axesOrder.push_back(idx);
  }

  f->Close();
  delete f;

  // An axis present in the binning map is variable; default is fully variable with rebin 1
  std::map<std::string, std::vector<std::vector<int>>> b;
  for (const auto & axisName : axisNames) {
    if (cfg.contains("binning") && cfg["binning"].contains(axisName)) {
      b[axisName] = cfg["binning"][axisName].get<std::vector<std::vector<int>>>();
    }
    else {
      b[axisName] = {{1}};
    }
  }

  std::string outputFile = cfg.value("outputFile", std::string("imported_ngnt.root"));
  NGnTree *   ngnt       = new NGnTree(axes, outputFile);
  if (ngnt->IsZombie()) {
    NLogError("NGnTree::Import: Failed to create NGnTree for output file '%s' !!!", outputFile.c_str());
    delete ngnt;
    return nullptr;
  }
  ngnt->GetBinning()->AddBinningDefinition("default", b);
  if (!paramNames.empty()) {
    ngnt->InitParameters(paramNames);
  }

  cfg["inputFile"]      = inFile;
  cfg["inputDirectory"] = directory;
  cfg["_axesOrder"]     = axesOrder;
  cfg["_parameterAxis"] = parameterAxisIdx;

  Ndmspc::NGnProcessFuncPtr processFunc = [](Ndmspc::NBinningPoint * point, TList * /*output*/, TList * outputPoint,
                                             int /*threadId*/) {
    if (point == nullptr) {
      NLogError("NGnTree::Import: Binning point is nullptr !!!");
      return;
    }
    json        cfg = point->GetCfg();
    std::string dir = cfg.value("inputDirectory", std::string(""));

    TFile * fIn = (TFile *)point->GetTempObject("inFile");
    if (!fIn) {
      std::string inFilename = cfg["inputFile"].get<std::string>();
      TFile *     fTmp       = gFile;
      fIn                    = NUtils::OpenFile(inFilename);
      if (!fIn || fIn->IsZombie()) {
        NLogError("NGnTree::Import: Cannot open input file '%s' !!!", inFilename.c_str());
        return;
      }
      point->SetTempObject("inFile", fIn);
      gFile = fTmp; // restore global file pointer (multi-threaded context)
    }

    // Cut map keyed by INPUT THnSparse axis index (base axis ranges are keyed by NGnTree axis index)
    std::vector<int>               axesOrder = cfg["_axesOrder"].get<std::vector<int>>();
    std::map<int, std::vector<int>> cut;
    for (const auto & [ngntIdx, mm] : point->GetBaseAxisRanges()) {
      cut[axesOrder[ngntIdx]] = mm;
    }

    json projections = cfg.value("projections", json::array());
    json titles      = cfg.value("titles", json::object());

    for (const auto & obj : cfg["objects"]) {
      std::string objName = obj.is_string() ? obj.get<std::string>() : obj["name"].get<std::string>();
      std::string objPath = NormalizeObjectPath(dir, objName);

      THnSparse * hns = (THnSparse *)point->GetTempObject("obj:" + objPath);
      if (!hns) {
        hns = (THnSparse *)fIn->Get(objPath.c_str());
        if (hns == nullptr) {
          NLogError("NGnTree::Import: THnSparse '%s' not found in input file !!!", objPath.c_str());
          continue;
        }
        point->SetTempObject("obj:" + objPath, hns);
      }

      // Cut on all variable axes for this bin
      NUtils::SetAxisRanges(hns, cut, true);

      // A **parameter-axis** import: this bin's slice projected along the parameter axis gives the entry's
      // parameters, and each of its bins is one (named by the axis' bin label).
      const int parameterAxisIdx = cfg.value("_parameterAxis", -1);
      if (parameterAxisIdx >= 0 && parameterAxisIdx < hns->GetNdimensions()) {
        TH1 * hParam = (TH1 *)hns->Projection(parameterAxisIdx, "O");
        if (hParam != nullptr) {
          if (Ndmspc::NParameters * params = point->GetParameters()) {
            for (int bin = 1; bin <= hParam->GetNbinsX(); bin++) {
              params->SetParameter(bin, hParam->GetBinContent(bin), hParam->GetBinError(bin));
            }
          }

          // What the entry shows, as **markdown**: the slice it belongs to, then a table of its parameters.
          // It is the point's **first** object — ahead of the objects a path names — so the result is what a
          // viewer reads first. The histogram is not stored: the numbers live in `_params`, and this is how
          // a person reads them.
          if (hParam->GetEntries() > 0) {
            auto * log = new Ndmspc::NLogString("parameters", "Parameters");
            log->SetType("md");
            const std::string slice = point->GetString("", false);
            if (!slice.empty()) {
              log->AddLine("**%s**", slice.c_str());
              // A table has to start its own block, or it is read as the tail of the paragraph above it.
              log->AddLine();
            }
            log->AddLine("| Parameter | Value | Error |");
            log->AddLine("| --- | --- | --- |");
            for (int bin = 1; bin <= hParam->GetNbinsX(); bin++) {
              const char * label = hParam->GetXaxis()->GetBinLabel(bin);
              log->AddLine("| %s | %.6g | %.6g |", (label != nullptr && label[0] != '\0') ? label : "?",
                           hParam->GetBinContent(bin), hParam->GetBinError(bin));
            }
            outputPoint->Add(log);
          }
          delete hParam;
        }
      }

      // The objects this bin's path names (`retrieveObjects`, the macro's cfg["objects"] map): each is
      // `<prefix><axis fragments><sufix>` — the fragments built from the axes' own entries.
      if (cfg.contains("retrieveObjects") && cfg["retrieveObjects"].is_object()) {
        for (const auto & [retrievedName, objCfg] : cfg["retrieveObjects"].items()) {
          const std::string objPath = NGnTree::BuildObjectPath(cfg, objCfg, point);
          TObject *         obj     = fIn->Get(objPath.c_str());
          if (obj == nullptr) {
            NLogWarning("NGnTree::Import: Cannot get object '%s' from file '%s' !!!", objPath.c_str(), fIn->GetName());
            continue;
          }
          if (obj->InheritsFrom(TCanvas::Class())) ((TCanvas *)obj)->SetName(retrievedName.c_str());
          outputPoint->Add(obj->Clone(retrievedName.c_str()));
        }
      }

      int projId = 0;
      for (const auto & spec : projections) {
        std::vector<int>         dims;
        std::vector<std::string> dimNames;
        for (const auto & dimName : spec) {
          std::string axisName = dimName.get<std::string>();
          for (int i = 0; i < hns->GetNdimensions(); i++) {
            if (axisName == hns->GetAxis(i)->GetName()) {
              dims.push_back(i);
              dimNames.push_back(axisName);
              break;
            }
          }
        }
        if (dims.empty()) {
          NLogWarning("NGnTree::Import: Projection %d of object '%s' has no valid axes !!!", projId, objName.c_str());
          projId++;
          continue;
        }

        TH1 * hProj = NUtils::ProjectTHnSparse(hns, dims, "O");
        if (hProj == nullptr) {
          projId++;
          continue;
        }
        hProj->SetName(TString::Format("%s_proj_%s", objName.c_str(), NUtils::Join(dimNames, '_').c_str()).Data());
        hProj->SetTitle(point->GetString("", false).c_str());
        // Projection axis titles: from the THnSparse axis, overridable via cfg["titles"], falling back
        // on the axis name (ROOT's Projection carries no title of its own).
        for (size_t k = 0; k < dims.size() && k < 3; k++) {
          TAxis *     srcAxis = hns->GetAxis(dims[k]);
          TAxis *     dstAxis = (k == 0) ? hProj->GetXaxis() : (k == 1) ? hProj->GetYaxis() : hProj->GetZaxis();
          std::string title   = srcAxis->GetTitle();
          if (titles.is_object() && titles.contains(srcAxis->GetName()) && titles[srcAxis->GetName()].is_string()) {
            title = titles[srcAxis->GetName()].get<std::string>();
          }
          if (title.empty()) title = srcAxis->GetName();
          dstAxis->SetTitle(title.c_str());
        }
        if (hProj->GetEntries() > 0) {
          outputPoint->Add(hProj);
        }
        else {
          delete hProj;
        }
        projId++;
      }
    }
  };

  Ndmspc::NGnBeginFuncPtr beginFunc = [](Ndmspc::NBinningPoint * /*point*/, int /*threadId*/) {
    NUtils::DisableObjectAutoRegistration();
  };

  Ndmspc::NGnEndFuncPtr endFunc = [](Ndmspc::NBinningPoint * point, int /*threadId*/) {
    TFile * f = (TFile *)point->GetTempObject("inFile");
    if (f) {
      f->Close();
      point->SetTempObject("inFile", nullptr);
    }
  };

  // A tree that failed to construct has no storage, and every later step dereferences it. Catch it here,
  // where the axes are still known, rather than at the segfault in Process.
  if (ngnt->IsZombie()) {
    NLogError("NGnTree::Import: the output NGnTree could not be created (no usable axes?)");
    delete ngnt;
    return nullptr;
  }

  bool rc = ngnt->Process(processFunc, cfg, "default", beginFunc, endFunc);
  delete ngnt;
  if (!rc) {
    NLogError("NGnTree::Import: Failed to process THnSparse import !!!");
    return nullptr;
  }
  return NGnTree::Open(outputFile);
}

/// \brief Default output file for an import that names none: the input file's path with `_ngnt.root` in
/// place of its extension (`.../PAR.root` -> `.../PAR_ngnt.root`), so it sits next to the input.
std::string DefaultImportedOutputFile(const std::string & inFile)
{
  const std::string::size_type slash = inFile.find_last_of('/');
  const std::string::size_type dot   = inFile.find_last_of('.');
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
    return inFile + "_ngnt.root";
  }
  return inFile.substr(0, dot) + "_ngnt.root";
}

} // namespace

NGnTree * NGnTree::Import(const std::string & jsonFile, const std::string & filename, const std::string & directory)
{

  json cfg;
  if (!NUtils::LoadJsonFile(cfg, jsonFile)) {
    NLogError("NGnTree::Import: Failed to load JSON file '%s'", jsonFile.c_str());
    return nullptr;
  }
  return Import(cfg, filename, directory);
}

NGnTree * NGnTree::Import(const json & cfg, const std::string & filename, const std::string & directory)
{
  ///
  /// Import from a configuration already in memory (a form's filled JSON) rather than from a JSON file
  ///

  std::string type       = cfg.value("type", "simple");
  std::string basedir    = cfg.value("basedir", "");
  std::string fileName   = filename.empty() ? cfg.value("filename", "") : filename;
  std::string dir        = directory.empty() ? cfg.value("directory", "") : directory;
  std::string outputFile = cfg.value("outputFile", "");

  // An entry may be a bare axis name or an object carrying its path template (`{name, mode, …}`, see
  // `BuildObjectPath`); a parameter-axis import need not name its axes at all.
  std::vector<std::string> headers;
  if (cfg.contains("axes") && cfg["axes"].is_array()) {
    for (const auto & entry : cfg["axes"]) {
      if (entry.is_string()) {
        headers.push_back(entry.get<std::string>());
      }
      else if (entry.is_object() && entry.contains("name") && entry["name"].is_string()) {
        headers.push_back(entry["name"].get<std::string>());
      }
    }
  }
  if (headers.empty() && !cfg.contains("parameterAxis")) {
    NLogWarning("NGnTree::Import: No 'axes' specified in configuration, proceeding with empty axes list ...");
  }

  std::map<std::string, std::vector<std::string>> filterAxes;
  std::vector<std::string>                        paramNames;
  if (cfg.contains("filter")) {
    if (cfg["filter"].contains("axes")) {
      for (auto & [axisName, axisValues] : cfg["filter"]["axes"].items()) {
        filterAxes[axisName] = axisValues.get<std::vector<std::string>>();
      }
    }
  }

  if (cfg.contains("parameters")) {
    for (const auto & param : cfg["parameters"]) {
      if (param.is_string()) {
        paramNames.push_back(param.get<std::string>());
      }
      else {
        if (param.is_object() && param.contains("name") && param["name"].is_string()) {
          paramNames.push_back(param["name"].get<std::string>());
        }
        else {
          NLogWarning("NGnTree::Import: Skipping invalid parameter filter entry: %s", param.dump().c_str());
        }
      }
    }
  }

  if (type == "thnsparse") {
    if (fileName.empty()) {
      NLogError("NGnTree::Import: 'filename' must be specified for THnSparse import !!!");
      return nullptr;
    }
    std::string inFile = fileName;
    if (!basedir.empty() && inFile.front() != '/') {
      inFile = basedir + "/" + inFile;
    }
    // An empty `outputFile` writes next to the input: `PAR.root` -> `PAR_ngnt.root` in the same path.
    if (outputFile.empty()) {
      outputFile = DefaultImportedOutputFile(inFile);
    }
    json cfgOut          = cfg;
    cfgOut["outputFile"] = outputFile;
    return ImportTHnSparseObjects(inFile, dir, paramNames, cfgOut);
  }

  if (basedir.empty() || fileName.empty()) {
    NLogError("NGnTree::Import: 'basedir' and 'filename' must be specified in the configuration !!!");
    return nullptr;
  }

  if (outputFile.empty()) {
    outputFile = "imported_ngnt.root";
  }

  if (type == "simple") {
    std::string paramsHistoName = cfg.value("paramsObjectName", "hParameters");
    return ImportSimple(basedir, fileName, headers, paramNames, filterAxes, outputFile, paramsHistoName);
  }
  else if (type == "ngnt") {
    return ImportNgnt(basedir, fileName, headers, paramNames, filterAxes, outputFile);
  }
  else {
    NLogError("NGnTree::Import: Unknown import type '%s' specified in configuration !!!", type.c_str());
    return nullptr;
  }
}

NGnTree * NGnTree::ImportNgnt(const std::string & findPath, const std::string & fileName,
                              const std::vector<std::string> & headers, const std::vector<std::string> & params,
                              const std::map<std::string, std::vector<std::string>> & filterAxes,
                              const std::string &                                     outputFile)
{
  ///
  /// Import NGnTree from mutiple files in the given path
  ///

  // remove trailing slash from findPath if exists
  std::string findPathClean = findPath;
  if (!findPathClean.empty() && findPathClean.back() == '/') {
    findPathClean.pop_back();
  }

  std::vector<std::string> paths = NUtils::Find(findPathClean, fileName);
  NLogInfo("NGnTree::ImportNgnt: Found %zu files to import ...", paths.size());

  TObjArray * ngntArray = NUtils::AxesFromDirectory(paths, findPathClean, fileName, headers, filterAxes);
  int         nDirAxes  = ngntArray->GetEntries();

  NGnTree * ngntFirst = NGnTree::Open(paths[0]);
  if (!ngntFirst || ngntFirst->IsZombie()) {
    NLogError("NGnTree::ImportNgnt: Failed to open first file '%s' for importing !!!", paths[0].c_str());
    return nullptr;
  }
  // Add all axes from ngntFirst to ngntArray
  for (const auto & axis : ngntFirst->GetBinning()->GetAxes()) {
    ngntArray->Add(axis->Clone());
  }
  ngntFirst->Close(false);

  std::map<std::string, std::vector<std::vector<int>>> b;

  for (int i = 0; i < ngntArray->GetEntries(); i++) {
    TAxis * axis = (TAxis *)ngntArray->At(i);
    b[axis->GetName()].push_back({1});
  }

  NGnTree * ngnt = new NGnTree(ngntArray, outputFile);
  ngnt->SetIsPureCopy(true);

  // The directory axes describe a sparse set: only the files that exist are real points. Filling
  // the product of their labels would enumerate millions of combinations for a handful of files,
  // so the points are pinned to what was found and the content axes (which every point leaves
  // open) are the only ones expanded.
  std::vector<std::vector<NBinningPointAxis>> points;
  for (const auto & labels : NUtils::LabelsFromDirectory(paths, findPathClean, fileName, headers)) {
    std::vector<NBinningPointAxis> point;
    for (const auto & label : labels) point.push_back(NBinningPointAxis::Label(label));
    points.push_back(std::move(point));
  }
  if (points.empty()) {
    NLogWarning("NGnTree::ImportNgnt: No directory labels for the %zu file(s); filling the full product",
                paths.size());
    ngnt->GetBinning()->AddBinningDefinition("default", b);
  }
  else {
    ngnt->GetBinning()->AddBinningDefinition("default", b, points);
  }

  if (params.size() > 0) {
    ngnt->InitParameters(params);
  }

  json cfg;
  cfg["basedir"]    = findPathClean;
  cfg["filename"]   = fileName;
  cfg["nDirAxes"]   = nDirAxes;
  cfg["headers"]    = headers;
  cfg["parameters"] = params;
  // cfg["ndmspc"]["shared"]["currentFileName"]  = "";

  // NLogDebug("%s", cfg.dump(2).c_str());
  // return ngnt;

  Ndmspc::NGnProcessFuncPtr processFunc = [](Ndmspc::NBinningPoint * point, TList * /*output*/, TList * outputPoint,
                                             int /*threadId*/) {
    // point->Print();
    NLogDebug("NGnTree::ImportNgnt: %s", point->GetString().c_str());

    json        cfg      = point->GetCfg();
    std::string filename = cfg["basedir"].get<std::string>();
    filename += "/";
    for (auto & header : cfg["headers"]) {
      filename += point->GetBinLabel(header.get<std::string>());
      filename += "/";
    }
    // filename += "/";
    // filename += point->GetBinLabel("c");
    // filename += point->GetBinLabel("year");
    // filename += "/";
    filename += cfg["filename"].get<std::string>();

    std::vector<std::string> parameters = cfg["parameters"].get<std::vector<std::string>>();

    NGnTree * ngnt = (NGnTree *)point->GetTempObject("file");
    if (!ngnt || filename.compare(ngnt->GetStorageTree()->GetFileName()) != 0) {
      NLogDebug("NGnTree::ImportNgnt: Opening file '%s' ...", filename.c_str());
      if (ngnt) {
        NLogDebug("NGnTree::ImportNgnt: Closing previously opened file '%s' ...",
                  ngnt->GetStorageTree()->GetFileName().c_str());
        ngnt->Close(false);
        delete ngnt;
        point->SetTempObject("file", nullptr);
      }
      ngnt = NGnTree::Open(filename.c_str());
      if (!ngnt || ngnt->IsZombie()) {
        NLogError("NGnTree::Import: Cannot open file '%s'", filename.c_str());
        point->SetTempObject("file", nullptr);
        return;
      }
      point->SetTempObject("file", ngnt);
    }

    int     nDirAxes = cfg["nDirAxes"].get<int>();
    Int_t * coords   = point->GetCoords();
    // std::string coordsStr = NUtils::GetCoordsString(NUtils::ArrayToVector(coords, point->GetNDimensionsContent()));
    // NLogInfo("NGnTree::Import: Processing point with coords %s ...", coordsStr.c_str());

    Long64_t entryNumber =
        ngnt->GetBinning()->GetContent()->GetBin(&coords[3 * nDirAxes], kFALSE); // skip first 3 dir axes
    NLogDebug("NGnTree::ImportNgnt: Corresponding entry number in file '%s' is %lld", filename.c_str(), entryNumber);

    ngnt->GetEntry(entryNumber);

    // set all branches from ngnt to branch addresses in current object
    for (const auto & kv : ngnt->GetStorageTree()->GetBranchesMap()) {
      // if kv.first is "_params", set parameters
      if (kv.first == "_params" && parameters.size() > 0) {
        NParameters * paramsIn      = (NParameters *)kv.second.GetObject();
        NParameters * paramsCurrent = (NParameters *)point->GetParameters();
        if (paramsIn && paramsCurrent) {
          // paramsIn->Print();

          for (const auto & param : parameters) {
            NLogDebug("NGnTree::ImportNgnt: Setting parameter '%s' to value '%.2f +/- %.2f' ...", param.c_str(),
                      paramsIn->GetParameter(param.c_str()), paramsIn->GetParameterError(param.c_str()));
            paramsCurrent->SetParameter(param.c_str(), paramsIn->GetParameter(param.c_str()),
                                        paramsIn->GetParameterError(param.c_str()));
          }
        }
        continue;
      }

      // check if branch exists in current storage tree
      if (point->GetStorageTree()->GetBranch(kv.first) == nullptr) {
        NLogTrace("NGnTree::ImportNgnt: Adding branch '%s' to storage tree ...", kv.first.c_str());
        point->GetStorageTree()->AddBranch(kv.first, nullptr, kv.second.GetObjectClassName());
      }
      NLogTrace("NGnTree::ImportNgnt: Setting branch address for branch '%s' ...", kv.first.c_str());
      point->GetTreeStorage()->GetBranch(kv.first)->SetAddress(kv.second.GetObject());
    }
    outputPoint->Add(new TH1S("source_file", filename.c_str(), 1, 0.5, 1.5));
  };
  Ndmspc::NGnBeginFuncPtr beginFunc = [](Ndmspc::NBinningPoint * /*point*/, int /*threadId*/) {
    NUtils::DisableObjectAutoRegistration();
  };

  Ndmspc::NGnEndFuncPtr endFunc = [](Ndmspc::NBinningPoint * point, int /*threadId*/) {
    NGnTree * ngnt = (NGnTree *)point->GetTempObject("file");
    if (ngnt) {
      NLogDebug("NGnTree::ImportNgnt: Closing last file '%s' ...", ngnt->GetStorageTree()->GetFileName().c_str());
      // ngnt->Close(false);
      delete ngnt;
      point->SetTempObject("file", nullptr);
    }
  };

  ngnt->Process(processFunc, cfg, "", beginFunc, endFunc);
  ngnt = NGnTree::Open(outputFile.c_str());
  return ngnt;
}

NGnTree * NGnTree::ImportSimple(const std::string & findPath, const std::string & fileName,
                                const std::vector<std::string> & headers, const std::vector<std::string> & params,
                                const std::map<std::string, std::vector<std::string>> & filterAxes, std::string outFile,
                                const std::string & paramsHistoName)
{

  // remove trailing slash from findPath if exists
  std::string findPathClean = findPath;
  if (!findPathClean.empty() && findPathClean.back() == '/') {
    findPathClean.pop_back();
  }

  std::vector<std::string> paths = Ndmspc::NUtils::Find(findPathClean, fileName);
  NLogInfo("NGnTree::ImportSimple: Found %zu files to import ...", paths.size());

  TObjArray * ngntArray = Ndmspc::NUtils::AxesFromDirectory(paths, findPathClean, fileName, headers, filterAxes);

  Ndmspc::NGnTree * ngnt = new Ndmspc::NGnTree(ngntArray, outFile);

  std::map<std::string, std::vector<std::vector<int>>> b;

  for (int i = 0; i < ngntArray->GetEntries(); i++) {
    TAxis * axis = (TAxis *)ngntArray->At(i);
    b[axis->GetName()].push_back({1});
  }
  ngnt->GetBinning()->AddBinningDefinition("default", b);

  NLogInfo("NGnTree::ImportSimple: Opening file '%s' and parameters histogram '%s' ...", paths[0].c_str(),
           paramsHistoName.c_str());

  std::vector<std::string> paramNames;
  TFile *                  fIn     = NUtils::OpenFile(paths[0]);
  TH1 *                    hParams = (TH1 *)fIn->Get(paramsHistoName.c_str());
  if (!hParams) {
    NLogWarning("NGnTree::ImportSimple: Parameters histogram '%s' not found in file '%s' !!!", paramsHistoName.c_str(),
                paths[0].c_str());
  }
  else {

    for (Int_t i = 1; i <= hParams->GetNbinsX(); i++) {
      std::string l = hParams->GetXaxis()->GetBinLabel(i);
      NLogInfo("NGnTree::ImportSimple: Adding parameter '%s' ...", l.c_str());
      paramNames.push_back(l);
    }
  }
  fIn->Close();

  json cfg;
  cfg["basedir"]         = findPath;
  cfg["filename"]        = fileName;
  cfg["headers"]         = headers;
  cfg["parameters"]      = params;
  cfg["paramsHistoName"] = paramsHistoName;

  if (params.size() > 0) {
    NLogInfo("NGnTree::ImportSimple: Initializing parameters from configuration ...");
    paramNames = params;
  }
  if (paramNames.size() > 0) ngnt->InitParameters(paramNames);

  // Define the processing function
  Ndmspc::NGnProcessFuncPtr processFunc = [](Ndmspc::NBinningPoint * point, TList * /*output*/, TList * outputPoint,
                                             int /*threadId*/) {
    // print the title of the binning point
    NLogInfo("NGnTree::ImportSimple: title : %s", point->GetString().c_str());
    json        cfg      = point->GetCfg();
    std::string filename = cfg["basedir"].get<std::string>();
    filename += "/";
    for (auto & header : cfg["headers"]) {
      filename += point->GetBinLabel(header.get<std::string>());
      filename += "/";
    }
    filename += cfg["filename"].get<std::string>();

    std::vector<std::string> parameterNames = cfg["parameters"].get<std::vector<std::string>>();

    NLogInfo("NGnTree::ImportSimple: Opening file '%s' ...", filename.c_str());
    TFile * fIn = NUtils::OpenFile(filename);
    if (!fIn) {
      NLogError("NGnTree::ImportSimple: File '%s' was not found or could not be opened ...", filename.c_str());
      return;
    }

    // loop over all keys in the file and print their names
    TIter  next(fIn->GetListOfKeys());
    TKey * key;
    while ((key = (TKey *)next())) {
      NLogDebug("NGnTree::ImportSimple: Found key: '%s'", key->GetName());
      if (std::string(key->GetName()) == cfg["paramsHistoName"].get<std::string>()) {
        // NLogInfo("Found parameters histogram: %s", key->GetName());
        TH1 *                 h      = (TH1 *)key->ReadObj();
        Ndmspc::NParameters * params = point->GetParameters();
        if (!params) {
          NLogError("NGnTree::ImportSimple: Could not get parameters for point %s", point->GetString().c_str());
          continue;
        }

        if (parameterNames.empty()) {
          std::string info;
          for (int bin = 1; bin <= h->GetNbinsX(); bin++) {
            info += TString::Format("%s: %f +/- %f; ", h->GetXaxis()->GetBinLabel(bin), h->GetBinContent(bin),
                                    h->GetBinError(bin));

            params->SetParameter(bin, h->GetBinContent(bin), h->GetBinError(bin));
          }
          NLogTrace("NGnTree::ImportSimple: Found '%s' %s !!!", point->GetString().c_str(), info.c_str());
        }
        else {
          for (size_t i = 0; i < parameterNames.size(); i++) {
            int bin = h->GetXaxis()->FindBin(parameterNames[i].c_str());

            if (bin < 1 || bin > h->GetNbinsX()) {
              NLogWarning("NGnTree::ImportSimple: Parameter '%s' not found in histogram '%s' for point %s !!!",
                          parameterNames[i].c_str(), key->GetName(), point->GetString().c_str());
              continue;
            }
            double value = h->GetBinContent(bin);
            double error = h->GetBinError(bin);
            params->SetParameter(parameterNames[i].c_str(), value, error);
            NLogDebug("NGnTree::ImportSimple: Set parameter '%s' to value '%.2f +/- %.2f' ...",
                      parameterNames[i].c_str(), value, error);
          }
        }
      }
      else {
        TObject * obj = key->ReadObj();
        if (obj) {
          // Detach from the file so the object is not deleted when fIn is closed below
          if (TH1 * h1 = dynamic_cast<TH1 *>(obj)) {
            h1->SetDirectory(nullptr);
          }
          else if (TTree * t = dynamic_cast<TTree *>(obj)) {
            t->SetDirectory(nullptr);
          }
          else {
            fIn->Remove(obj);
          }
          outputPoint->Add(obj);
        }
      }
    }

    fIn->Close();
  };

  // execute the processing function
  ngnt->Process(processFunc, cfg);

  // Clean up
  delete ngnt;

  ngnt = NGnTree::Open(outFile.c_str());
  return ngnt;
}

std::string NGnTree::BuildObjectPath(const json & cfg, const json & objCfg, const NBinningPoint * point)
{
  std::string objPath = "";
  if (objCfg.contains("prefix") && objCfg["prefix"].is_string()) {
    objPath = objCfg["prefix"].get<std::string>();
  }

  std::string axisObjectDefaultFormat =
      (cfg.contains("axisObjectDefaultFormat") && cfg["axisObjectDefaultFormat"].is_string())
          ? cfg["axisObjectDefaultFormat"].get<std::string>()
          : "%.2f_%.2f";
  std::string axisDefaultSeparator =
      (cfg.contains("axisDefaultSeparator") && cfg["axisDefaultSeparator"].is_string())
          ? cfg["axisDefaultSeparator"].get<std::string>()
          : "/";

  std::string lastSep;
  for (auto & axisEntry : cfg["axes"]) {
    std::string axisName;
    std::string mode;
    std::string format;

    if (axisEntry.is_string()) {
      axisName = axisEntry.get<std::string>();
      if (axisObjectDefaultFormat.empty()) {
        mode = "bin";
      }
      else {
        mode   = "minmax";
        format = axisObjectDefaultFormat;
      }
    }
    else if (axisEntry.is_object()) {
      if (axisEntry.contains("name") && axisEntry["name"].is_string()) {
        axisName = axisEntry["name"].get<std::string>();
      }
      else {
        continue;
      }
      if (axisEntry.contains("mode") && axisEntry["mode"].is_string()) {
        mode = axisEntry["mode"].get<std::string>();
      }
      if (axisEntry.contains("format") && axisEntry["format"].is_string()) {
        format = axisEntry["format"].get<std::string>();
      }
    }
    else {
      continue;
    }

    if (mode.empty()) {
      if (axisObjectDefaultFormat.empty())
        mode = "bin";
      else
        mode = "minmax";
    }
    if (format.empty()) {
      if (mode == "minmax")
        format = axisObjectDefaultFormat.empty() ? "%.2f_%.2f" : axisObjectDefaultFormat;
      else if (mode == "bin")
        format = "%d";
      else
        format = "%.2f";
    }

    if (mode == "minmax") {
      double min = point->GetBinMin(axisName);
      double max = point->GetBinMax(axisName);
      objPath += TString::Format(format.c_str(), min, max).Data();
    }
    else if (mode == "min") {
      double min = point->GetBinMin(axisName);
      objPath += TString::Format(format.c_str(), min).Data();
    }
    else if (mode == "max") {
      double max = point->GetBinMax(axisName);
      objPath += TString::Format(format.c_str(), max).Data();
    }
    else if (mode == "center") {
      double c = point->GetBinCenter(axisName);
      objPath += TString::Format(format.c_str(), c).Data();
    }
    else if (mode == "label") {
      std::string lbl = point->GetBinLabel(axisName);
      objPath += lbl;
    }
    else if (mode == "bin") {
      objPath += std::to_string(point->GetBin(axisName));
    }
    else {
      objPath += std::to_string(point->GetBin(axisName));
    }

    std::string sep = axisDefaultSeparator;
    if (axisEntry.is_object() && axisEntry.contains("sufix") && axisEntry["sufix"].is_string()) {
      sep = axisEntry["sufix"].get<std::string>();
    }
    objPath += sep;
    lastSep = sep;
  }

  if (!lastSep.empty() && objPath.size() >= lastSep.size()) {
    objPath = objPath.substr(0, objPath.size() - lastSep.size());
  }
  if (objCfg.contains("sufix") && objCfg["sufix"].is_string()) {
    objPath += objCfg["sufix"].get<std::string>();
  }

  return objPath;
}

} // namespace Ndmspc
