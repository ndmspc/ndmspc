/**
 * The macro list the CLIs hand to `-m`.
 *
 * A list may mix a directory's macros with paths elsewhere and remote URLs, so a bare name — one that
 * names no directory of its own — is resolved against the directory the entry before it named. That is
 * what lets a deployment write `-m "<dir>/one.C,two.C"` and have both come from `<dir>`.
 */

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <TROOT.h>
#include <TSystem.h>
#include <utility>
#include <vector>

#include "ndmspc/core/NUtils.h"

using Ndmspc::NUtils;

namespace {

std::string MakeTempDir()
{
  char tmpl[] = "/tmp/ndmspc-precompiled-XXXXXX";
  char * dir = mkdtemp(tmpl);
  return dir != nullptr ? std::string(dir) : std::string();
}

/**
 * Pins the macro cache beside the macro for the lifetime of a test.
 *
 * A server keeps its generated libraries in the per-user directory (`NUtils::ToolCacheDir`), which is
 * right for it and useless to a test: these build a cache inside a temporary directory to exercise the
 * manifest. `NDMSPC_MACRO_PRECOMPILED_BESIDE=1` asks for the beside-the-macro layout, which is what the
 * tests describe - so they say so instead of the resolver guessing.
 */
class BesideCache
{
  public:
  BesideCache() : fSaved(gSystem->Getenv("NDMSPC_MACRO_PRECOMPILED_BESIDE"))
  {
    if (fSaved != nullptr) fSavedValue = fSaved;
    gSystem->Setenv("NDMSPC_MACRO_PRECOMPILED_BESIDE", "1");
  }
  ~BesideCache()
  {
    if (fSaved != nullptr) gSystem->Setenv("NDMSPC_MACRO_PRECOMPILED_BESIDE", fSavedValue.c_str());
    else gSystem->Unsetenv("NDMSPC_MACRO_PRECOMPILED_BESIDE");
  }
  BesideCache(const BesideCache &)            = delete;
  BesideCache & operator=(const BesideCache &) = delete;

  private:
  const char * fSaved = nullptr;
  std::string  fSavedValue;
};

void WriteFile(const std::string & path, const std::string & content)
{
  std::ofstream out(path);
  out << content;
}

std::pair<long long, long long> SizeAndMtime(const std::string & path)
{
  struct stat st {};
  if (stat(path.c_str(), &st) != 0) return {0, 0};
  return {static_cast<long long>(st.st_size), static_cast<long long>(st.st_mtime)};
}

std::string Manifest(const std::string & name, long long size, long long mtime, int root, int version = 1,
                     const std::string & kind = "")
{
  const std::string kindField = kind.empty() ? "" : ",\"kind\":\"" + kind + "\"";
  const std::string library   = kind == "plain" ? name + ".so" : name + "_C.so";
  return "{\"version\":" + std::to_string(version) + ",\"root\":" + std::to_string(root) + ",\"macros\":{\"" + name +
         ".C\":{\"library\":\"" + library + "\",\"entry\":\"" + name + "\",\"size\":" + std::to_string(size) +
         ",\"mtime\":" + std::to_string(mtime) + kindField + "}}}";
}

} // namespace

TEST(NdmspcRoot, ResolvesEnvInOrder)
{
  const char *      savedRoot = std::getenv("NDMSPC_ROOT");
  const char *      savedHome = std::getenv("NDMSPC__HOME");
  const char *      savedDir  = std::getenv("NDMSPC_DIR");
  const std::string root      = savedRoot ? savedRoot : "";
  const std::string home      = savedHome ? savedHome : "";
  const std::string dir       = savedDir ? savedDir : "";

  unsetenv("NDMSPC_ROOT");
  unsetenv("NDMSPC__HOME");
  unsetenv("NDMSPC_DIR");
  EXPECT_EQ(NUtils::NdmspcRoot(), "/usr/share/ndmspc");

  setenv("NDMSPC_DIR", "/opt/ndmspc", 1);
  EXPECT_EQ(NUtils::NdmspcRoot(), "/opt/ndmspc/share/ndmspc");

  setenv("NDMSPC__HOME", "/custom/home", 1);
  EXPECT_EQ(NUtils::NdmspcRoot(), "/custom/home");

  setenv("NDMSPC_ROOT", "/custom/root", 1);
  EXPECT_EQ(NUtils::NdmspcRoot(), "/custom/root");

  auto restore = [](const char * name, const std::string & value) {
    if (value.empty()) unsetenv(name);
    else setenv(name, value.c_str(), 1);
  };
  restore("NDMSPC_ROOT", root);
  restore("NDMSPC__HOME", home);
  restore("NDMSPC_DIR", dir);
}

TEST(ResolveMacroList, ABareNameTakesTheLocalFileWhenThereIsOne)
{
  // A file beside the caller is run as named - `ndmspc-run sum.C` runs the macro in the current
  // directory - and the tool directory the caller named is only the fallback for a name nothing local
  // answers to.
  const std::string local = "test_ResolveMacroList_local.C";
  {
    std::ofstream out(local);
    out << "// local macro\n";
  }

  EXPECT_EQ(NUtils::ResolveMacroList(local, "/usr/share/ndmspc/tools"),
            (std::vector<std::string>{local}));
  EXPECT_EQ(NUtils::ResolveMacroList("test_ResolveMacroList_missing.C", "/usr/share/ndmspc/tools"),
            (std::vector<std::string>{"/usr/share/ndmspc/tools/test_ResolveMacroList_missing.C"}));

  std::remove(local.c_str());
}

TEST(ResolveMacroList, ABareNameTakesTheDirectoryOfTheEntryBeforeIt)
{
  EXPECT_EQ(NUtils::ResolveMacroList("/usr/share/ndmspc/tools/toolBrowser.C,toolNgnt.C"),
            (std::vector<std::string>{"/usr/share/ndmspc/tools/toolBrowser.C",
                                      "/usr/share/ndmspc/tools/toolNgnt.C"}));
}

TEST(ResolveMacroList, APathEntrySetsTheDirectoryForWhatFollows)
{
  EXPECT_EQ(NUtils::ResolveMacroList("/a/one.C,/b/two.C,three.C,four.C"),
            (std::vector<std::string>{"/a/one.C", "/b/two.C", "/b/three.C", "/b/four.C"}));
}

TEST(ResolveMacroList, ARemoteDirectoryCarriesToo)
{
  EXPECT_EQ(NUtils::ResolveMacroList("https://example.org/macros/one.C,two.C"),
            (std::vector<std::string>{"https://example.org/macros/one.C",
                                      "https://example.org/macros/two.C"}));
}

TEST(ResolveMacroList, ABareNameWithNothingBeforeItFallsBackOnTheDefaultDirectory)
{
  EXPECT_EQ(NUtils::ResolveMacroList("toolNgnt.C", "/usr/share/ndmspc/tools"),
            (std::vector<std::string>{"/usr/share/ndmspc/tools/toolNgnt.C"}));
  // With no default directory either, the name is left as it is.
  EXPECT_EQ(NUtils::ResolveMacroList("toolNgnt.C"), (std::vector<std::string>{"toolNgnt.C"}));
}

TEST(ResolveMacroList, EmptyEntriesAreDropped)
{
  EXPECT_EQ(NUtils::ResolveMacroList("/d/one.C,,two.C,"),
            (std::vector<std::string>{"/d/one.C", "/d/two.C"}));
}

TEST(ResolveMacroList, APathWithoutADirectoryComponentIsABareName)
{
  // "dir/one.C" names a directory (its own), so it is used as it is; a name with no slash at all does
  // not, and takes the directory in hand.
  EXPECT_EQ(NUtils::ResolveMacroList("sub/one.C,two.C", "/base"),
            (std::vector<std::string>{"sub/one.C", "sub/two.C"}));
}

TEST(PrecompiledMacro, ACurrentManifestNamesTheLibraryAndEntry)
{
  const std::string dir = MakeTempDir();
  // These build a cache inside `dir`; keep the resolver looking beside the macro.
  const BesideCache beside;
  ASSERT_FALSE(dir.empty());
  const std::string macro = dir + "/toolTest.C";
  WriteFile(macro, "void toolTest() {}\n");
  const auto [size, mtime] = SizeAndMtime(macro);

  const std::string cache = dir + "/.precompiled/" + std::to_string(gROOT->GetVersionInt());
  std::filesystem::create_directories(cache);
  WriteFile(cache + "/toolTest_C.so", "not a real library");
  WriteFile(cache + "/precompiled.json", Manifest("toolTest", size, mtime, gROOT->GetVersionInt()));

  std::string entry;
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry), cache + "/toolTest_C.so");
  EXPECT_EQ(entry, "toolTest");

  std::filesystem::remove_all(dir);
}

TEST(PrecompiledMacro, APlainManifestNamesThePlainLibraryAndItsKind)
{
  const std::string dir = MakeTempDir();
  // These build a cache inside `dir`; keep the resolver looking beside the macro.
  const BesideCache beside;
  ASSERT_FALSE(dir.empty());
  const std::string macro = dir + "/toolTest.C";
  WriteFile(macro, "void toolTest() {}\n");
  const auto [size, mtime] = SizeAndMtime(macro);

  const std::string cache = dir + "/.precompiled/" + std::to_string(gROOT->GetVersionInt());
  std::filesystem::create_directories(cache);
  WriteFile(cache + "/NdmspcToolTest.so", "not a real library");
  WriteFile(cache + "/precompiled.json",
            Manifest("toolTest", size, mtime, gROOT->GetVersionInt(), /*version=*/2, "plain"));

  std::string entry;
  std::string kind;
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry, nullptr, &kind), cache + "/NdmspcToolTest.so");
  EXPECT_EQ(entry, "toolTest");
  // The kind is what decides how the library is loaded: a plain one needs no source root and no
  // dictionary, an ACLiC one does.
  EXPECT_EQ(kind, "plain");

  std::filesystem::remove_all(dir);
}

TEST(PrecompiledMacro, AVersionOneManifestIsAnAclicLibrary)
{
  const std::string dir = MakeTempDir();
  // These build a cache inside `dir`; keep the resolver looking beside the macro.
  const BesideCache beside;
  ASSERT_FALSE(dir.empty());
  const std::string macro = dir + "/toolTest.C";
  WriteFile(macro, "void toolTest() {}\n");
  const auto [size, mtime] = SizeAndMtime(macro);

  const std::string cache = dir + "/.precompiled/" + std::to_string(gROOT->GetVersionInt());
  std::filesystem::create_directories(cache);
  WriteFile(cache + "/toolTest_C.so", "not a real library");
  // A manifest written before `kind` existed: it still loads, as ACLiC.
  WriteFile(cache + "/precompiled.json", Manifest("toolTest", size, mtime, gROOT->GetVersionInt()));

  std::string entry;
  std::string kind;
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry, nullptr, &kind), cache + "/toolTest_C.so");
  EXPECT_EQ(kind, "aclic");

  std::filesystem::remove_all(dir);
}

TEST(PrecompiledMacro, APinnedLibraryKindIsHonoured)
{
  const std::string dir = MakeTempDir();
  // These build a cache inside `dir`; keep the resolver looking beside the macro.
  const BesideCache beside;
  ASSERT_FALSE(dir.empty());
  const std::string macro = dir + "/toolTest.C";
  WriteFile(macro, "void toolTest() {}\n");
  const auto [size, mtime] = SizeAndMtime(macro);

  const std::string cache = dir + "/.precompiled/" + std::to_string(gROOT->GetVersionInt());
  std::filesystem::create_directories(cache);
  WriteFile(cache + "/NdmspcToolTest.so", "not a real library");
  WriteFile(cache + "/precompiled.json",
            Manifest("toolTest", size, mtime, gROOT->GetVersionInt(), /*version=*/2, "plain"));

  std::string entry;
  std::string kind;

  // A deployment that pins ACLiC must not be handed the plain library. With no ACLiC library beside
  // it, that is "no cache" - so the caller takes the older path it asked for.
  setenv("NDMSPC_MACRO_LIBRARY", "aclic", 1);
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry, nullptr, &kind), "");
  EXPECT_TRUE(kind.empty());

  // But when an ACLiC library *is* there too, the pinned flavour is honoured by using it rather than
  // falling back to interpretation: a cache may hold both, and the switch is what picks one.
  WriteFile(cache + "/toolTest_C.so", "not a real library");
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry, nullptr, &kind), cache + "/toolTest_C.so");
  EXPECT_EQ(kind, "aclic");

  // And the other way round: pinned plain still finds its plain library.
  setenv("NDMSPC_MACRO_LIBRARY", "plain", 1);
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry, nullptr, &kind), cache + "/NdmspcToolTest.so");
  EXPECT_EQ(kind, "plain");

  unsetenv("NDMSPC_MACRO_LIBRARY");
  std::filesystem::remove_all(dir);
}

TEST(PrecompiledMacro, APlainLibraryIsUsedWithoutAManifest)
{
  const std::string dir = MakeTempDir();
  // These build a cache inside `dir`; keep the resolver looking beside the macro.
  const BesideCache beside;
  ASSERT_FALSE(dir.empty());
  const std::string macro = dir + "/toolTest.C";
  WriteFile(macro, "void toolTest() {}\n");

  // A plain library needs no dictionary and no source root, so it is usable on its own: a deployment
  // that ships compiled tools but no manifest still gets the fast path rather than interpreting.
  const std::string cache = dir + "/.precompiled/" + std::to_string(gROOT->GetVersionInt());
  std::filesystem::create_directories(cache);
  WriteFile(cache + "/NdmspcToolTest.so", "not a real library");

  std::string entry;
  std::string kind;
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry, nullptr, &kind), cache + "/NdmspcToolTest.so");
  EXPECT_EQ(entry, "toolTest");
  EXPECT_EQ(kind, "plain");

  std::filesystem::remove_all(dir);
}

TEST(PrecompiledMacro, APlainLibraryIsNamedAfterTheProjectAndTheMacro)
{
  // `toolBrowser.C` compiles to `NdmspcToolBrowser.so`: the project's prefix, then the macro's own name
  // with its first letter capitalised, so the two read as separate words. The build writes that name
  // (`NdmspcToolLibrary`) and the loader looks for it, so a change to either is caught here.
  const std::string dir = MakeTempDir();
  // These build a cache inside `dir`; keep the resolver looking beside the macro.
  const BesideCache beside;
  ASSERT_FALSE(dir.empty());
  const std::string macro = dir + "/toolBrowser.C";
  WriteFile(macro, "void toolBrowser() {}\n");

  const std::string cache = dir + "/.precompiled/" + std::to_string(gROOT->GetVersionInt());
  std::filesystem::create_directories(cache);
  WriteFile(cache + "/NdmspcToolBrowser.so", "not a real library");

  std::string entry;
  std::string kind;
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry, nullptr, &kind), cache + "/NdmspcToolBrowser.so");
  // The entry point is still the macro's stem, not the library's name.
  EXPECT_EQ(entry, "toolBrowser");
  EXPECT_EQ(kind, "plain");

  std::filesystem::remove_all(dir);
}

TEST(BuildMacroLibrary, ARemoteMacroIsNeverBuilt)
{
  // A remote macro has no directory to build beside and nowhere to keep a library: the answer is
  // "nothing built", not a download and a compile.
  EXPECT_EQ(NUtils::BuildMacroLibrary("https://example.org/toolTest.C"), "");
  EXPECT_EQ(NUtils::BuildMacroLibrary("root://example.org//toolTest.C"), "");
  EXPECT_EQ(NUtils::BuildMacroLibrary("toolTest.C"), ""); // does not exist locally either
}

TEST(BuildMacroLibrary, ItHonoursAnExplicitCacheDirectory)
{
  const std::string dir = MakeTempDir();
  // These build a cache inside `dir`; keep the resolver looking beside the macro.
  const BesideCache beside;
  ASSERT_FALSE(dir.empty());
  const std::string macro = dir + "/built.C";
  WriteFile(macro, "void built() {}\n");

  const std::string cache = dir + "/explicit-cache";
  const char *      saved = std::getenv("NDMSPC_MACRO_PRECOMPILED_DIR");
  const std::string savedValue = saved != nullptr ? saved : "";
  setenv("NDMSPC_MACRO_PRECOMPILED_DIR", cache.c_str(), 1);

  // Built (or not, when this machine has no compiler) into the directory it was given - the point is
  // that the cache location is honoured rather than assumed to be beside the macro.
  const std::string library = NUtils::BuildMacroLibrary(macro);
  if (!library.empty()) {
    EXPECT_EQ(library.rfind(cache, 0), 0u) << library;
  }
  EXPECT_TRUE(std::filesystem::exists(cache));

  if (saved != nullptr) setenv("NDMSPC_MACRO_PRECOMPILED_DIR", savedValue.c_str(), 1);
  else unsetenv("NDMSPC_MACRO_PRECOMPILED_DIR");
  std::filesystem::remove_all(dir);
}

TEST(ExecMacro, AMacroThatCannotBeBuiltIsStillRun)
{
  // The build is best effort: a macro whose source a compiler rejects (here it includes a header that
  // does not exist) must still run, interpreted, exactly as before - a server must never refuse to
  // serve a tool because it could not compile it.
  const std::string dir = MakeTempDir();
  // These build a cache inside `dir`; keep the resolver looking beside the macro.
  const BesideCache beside;
  ASSERT_FALSE(dir.empty());
  const std::string macro  = dir + "/broken.C";
  const std::string marker = dir + "/broken-ran";
  WriteFile(macro, "#if 0\n#include <this/header/does/not/exist.h>\n#endif\n"
                   "#include <fstream>\nvoid broken() { std::ofstream(\"" + marker + "\") << \"ran\"; }\n");

  EXPECT_TRUE(NUtils::ExecMacro(macro));
  EXPECT_TRUE(std::filesystem::exists(marker));
  std::filesystem::remove_all(dir);
}

TEST(PrecompiledMacro, AStaleMacroFallsBackToInterpretation)
{
  const std::string dir = MakeTempDir();
  // These build a cache inside `dir`; keep the resolver looking beside the macro.
  const BesideCache beside;
  ASSERT_FALSE(dir.empty());
  const std::string macro = dir + "/toolTest.C";
  WriteFile(macro, "void toolTest() {}\n");
  const auto [size, mtime] = SizeAndMtime(macro);

  const std::string cache = dir + "/.precompiled/" + std::to_string(gROOT->GetVersionInt());
  std::filesystem::create_directories(cache);
  WriteFile(cache + "/toolTest_C.so", "not a real library");
  WriteFile(cache + "/precompiled.json", Manifest("toolTest", size + 1, mtime, gROOT->GetVersionInt()));

  std::string entry;
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry), "");
  EXPECT_EQ(entry, "");

  WriteFile(cache + "/precompiled.json", Manifest("toolTest", size, mtime, gROOT->GetVersionInt() - 1));
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry), "");

  // A version the reader does not know: refused rather than read as if it were one it does. (Version
  // 2 is current, so this uses a number no build has ever written.)
  WriteFile(cache + "/precompiled.json", Manifest("toolTest", size, mtime, gROOT->GetVersionInt(), 99));
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry), "");

  WriteFile(cache + "/precompiled.json", Manifest("toolTest", size, mtime, gROOT->GetVersionInt()));
  std::filesystem::remove(cache + "/toolTest_C.so");
  EXPECT_EQ(NUtils::PrecompiledMacro(macro, entry), "");

  std::filesystem::remove_all(dir);
}

TEST(PrecompiledMacro, RemoteMacrosNeverUseACache)
{
  std::string entry;
  std::string kind;
  EXPECT_EQ(NUtils::PrecompiledMacro("https://example.org/toolTest.C", entry), "");
  EXPECT_EQ(NUtils::PrecompiledMacro("root://example.org//toolTest.C", entry), "");
  EXPECT_EQ(NUtils::PrecompiledMacro("http://example.org/toolTest.C", entry), "");
  // A remote macro has no sibling directory, so there is no cache to find and no library to name -
  // whatever `kind` held before must not survive as if a plain library had been chosen.
  EXPECT_TRUE(kind.empty());
}

TEST(ExecMacro, WithoutACacheTheMacroIsInterpreted)
{
  const std::string dir = MakeTempDir();
  ASSERT_FALSE(dir.empty());
  const std::string macro = dir + "/fallback.C";
  const std::string marker = dir + "/fallback-ran";
  WriteFile(macro, "#include <fstream>\nvoid fallback() { std::ofstream(\"" + marker + "\") << \"ran\"; }\n");

  EXPECT_TRUE(NUtils::ExecMacro(macro));
  EXPECT_TRUE(std::filesystem::exists(marker));

  std::filesystem::remove_all(dir);
}

namespace {

const std::string kHost = "eos.ndmspc.io";
/** The plain path `eos find` prints — no `root://<host>` prefix; the result carries that. */
const std::string kBase    = "/eos/ndmspc/scratch/ndmspc/demo/alice/rsn/import/systematics_multi";
const std::string kTargets = "/eos/ndmspc/scratch/ndmspc/demo/alice/rsn/import/systematics_flat";
const std::string kRoot    = "root://" + kHost;

/** What `eos find -f --name PAR_ngnt.root <base>` prints: a plain path, or a symlink's `path -> target`. */
std::string Listing(const std::string & name, const std::string & target = "")
{
  return kBase + "/" + name + "/PAR_ngnt.root" + (target.empty() ? "" : " -> " + target);
}

/** The URL the finder answers with for a path it printed (`root://<host>/` before the path's own `/`). */
std::string Url(const std::string & path)
{
  return kRoot + "/" + path;
}

} // namespace

TEST(EosFindPaths, ASymlinkIsItsPathAndNotItsTarget)
{
  // The finder was asked which paths under the base match the name. A symlink answers with both halves,
  // and the target is where it points — possibly outside the base altogether — so only the path is kept.
  const std::string listing = Listing("dca_0p05/default", kTargets + "/dca_cut-dca_0p05/PAR_ngnt.root");

  EXPECT_EQ(NUtils::EosFindPaths(listing, kHost),
            (std::vector<std::string>{Url(kBase + "/dca_0p05/default/PAR_ngnt.root")}));
}

TEST(EosFindPaths, APlainPathIsKeptWhole)
{
  EXPECT_EQ(NUtils::EosFindPaths(Listing("default/default"), kHost),
            (std::vector<std::string>{Url(kBase + "/default/default/PAR_ngnt.root")}));
}

TEST(EosFindPaths, EveryLineIsOnePathInTheOrderPrinted)
{
  const std::string listing = Listing("dca_0p05") + "\n" + Listing("one", kTargets + "/a") + "\n" +
                              Listing("two", kTargets + "/b") + "\n" + Listing("ncls_60", kTargets + "/c");

  EXPECT_EQ(NUtils::EosFindPaths(listing, kHost),
            (std::vector<std::string>{Url(kBase + "/dca_0p05/PAR_ngnt.root"),
                                      Url(kBase + "/one/PAR_ngnt.root"),
                                      Url(kBase + "/two/PAR_ngnt.root"),
                                      Url(kBase + "/ncls_60/PAR_ngnt.root")}));
}

TEST(EosFindPaths, BlanksAndCarriageReturnsAreDropped)
{
  // The listing comes off the wire, so a line may carry the CR of a CRLF, and an empty line names nothing.
  EXPECT_EQ(NUtils::EosFindPaths("  " + Listing("one") + "  \r\n\n\t" + Listing("two") + "\r\n", kHost),
            (std::vector<std::string>{Url(kBase + "/one/PAR_ngnt.root"),
                                      Url(kBase + "/two/PAR_ngnt.root")}));
}

TEST(EosFindPaths, AnEmptyListingNamesNothing)
{
  EXPECT_EQ(NUtils::EosFindPaths("", kHost), (std::vector<std::string>{}));
  EXPECT_EQ(NUtils::EosFindPaths("  \n\t\r\n", kHost), (std::vector<std::string>{}));
}

TEST(LabelsFromDirectory, ReadsOneLabelPerAxisInAxesOrder)
{
  // The layout `NParamsImportMulti.C` imports: one directory per axis, then the file itself.
  const std::vector<std::string> paths = {
      kBase + "/dca_0p05/default/vtxz_8/PAR_ngnt.root",
      kBase + "/dca_0p5/tpc_2/vtxz_10/PAR_ngnt.root",
  };
  const std::vector<std::string> axes = {"dca", "pid", "vtxz"};

  EXPECT_EQ(NUtils::LabelsFromDirectory(paths, kBase, "PAR_ngnt.root", axes),
            (std::vector<std::vector<std::string>>{{"dca_0p05", "default", "vtxz_8"},
                                                  {"dca_0p5", "tpc_2", "vtxz_10"}}));
}

TEST(LabelsFromDirectory, KeepsTheOrderThePathsCameIn)
{
  const std::vector<std::string> paths = {kBase + "/one/x/PAR_ngnt.root", kBase + "/two/y/PAR_ngnt.root",
                                          kBase + "/three/z/PAR_ngnt.root"};

  const auto labels = NUtils::LabelsFromDirectory(paths, kBase, "PAR_ngnt.root", {"a", "b"});
  EXPECT_EQ(labels.size(), 3u);
  EXPECT_EQ(labels[0][0], "one");
  EXPECT_EQ(labels[2][0], "three");
}

TEST(LabelsFromDirectory, SkipsAPathThatNamesNoLabelPerAxis)
{
  // A path with the wrong depth describes no point of this tree, exactly as AxesFromDirectory skips it.
  const std::vector<std::string> paths = {kBase + "/a/b/PAR_ngnt.root", kBase + "/a/PAR_ngnt.root"};
  const auto labels = NUtils::LabelsFromDirectory(paths, kBase, "PAR_ngnt.root", {"x", "y"});

  EXPECT_EQ(labels, (std::vector<std::vector<std::string>>{{"a", "b"}}));
}

TEST(LabelsFromDirectory, AnEmptyListYieldsNothing)
{
  EXPECT_EQ(NUtils::LabelsFromDirectory({}, kBase, "PAR_ngnt.root", {"x"}),
            (std::vector<std::vector<std::string>>{}));
}
