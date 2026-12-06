void RunDrawSelectionTests();
void RunDdsExportCoverageTests();
void RunSourceSetTests();
void RunTileLayoutTests();

int main() {
  RunDrawSelectionTests();
  RunDdsExportCoverageTests();
  RunSourceSetTests();
  RunTileLayoutTests();
  return 0;
}
