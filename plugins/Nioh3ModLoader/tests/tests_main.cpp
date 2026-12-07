void RunDrawSelectionTests();
void RunDdsExportCoverageTests();
void RunSourceSetTests();
void RunTileLayoutTests();
void RunTextureSubresourceTests();
void RunBcConvertTests();

int main() {
  RunDrawSelectionTests();
  RunDdsExportCoverageTests();
  RunSourceSetTests();
  RunTileLayoutTests();
  RunTextureSubresourceTests();
  RunBcConvertTests();
  return 0;
}
