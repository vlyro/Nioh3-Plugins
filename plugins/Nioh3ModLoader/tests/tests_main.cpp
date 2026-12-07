void RunDrawSelectionTests();
void RunDdsExportCoverageTests();
void RunSourceSetTests();
void RunTileLayoutTests();
void RunTextureSubresourceTests();

int main() {
  RunDrawSelectionTests();
  RunDdsExportCoverageTests();
  RunSourceSetTests();
  RunTileLayoutTests();
  RunTextureSubresourceTests();
  return 0;
}
