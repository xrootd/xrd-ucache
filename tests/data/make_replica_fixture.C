// Build a small TTree file whose baskets a replica converts, laid out past the
// file's first 128 KiB: LZMA (the default recompress_codecs list it), four
// branches of 4000-byte baskets interleaved through the file, values that
// LZMA does compress (no basket is left stored as it is).
//
//   root -l -b -q 'make_replica_fixture.C("replica_fixture.root")'
#include <TFile.h>
#include <TRandom3.h>
#include <TTree.h>

void make_replica_fixture(const char* path) {
  TFile f(path, "RECREATE", "", 207); // LZMA, level 7
  TTree t("Events", "Events");
  int nJet = 0;
  float pt[8], eta[8];
  double x = 0;
  long long event = 0;
  t.Branch("nJet", &nJet, "nJet/I", 4000);
  t.Branch("Jet_pt", pt, "Jet_pt[nJet]/F", 4000);
  t.Branch("Jet_eta", eta, "Jet_eta[nJet]/F", 4000);
  t.Branch("x", &x, "x/D", 4000);
  t.Branch("event", &event, "event/L", 4000);
  t.SetAutoFlush(2000);
  TRandom3 r(7);
  for (int i = 0; i < 12000; ++i) {
    event = i;
    nJet = i % 7;
    for (int k = 0; k < nJet; ++k) {
      pt[k] = static_cast<float>(static_cast<int>(r.Exp(40.) * 100) / 100.);
      eta[k] = static_cast<float>(static_cast<int>(r.Gaus(0, 2) * 1000) / 1000.);
    }
    x = static_cast<int>(r.Gaus(0, 10) * 100) / 100.;
    t.Fill();
  }
  t.Write();
}
