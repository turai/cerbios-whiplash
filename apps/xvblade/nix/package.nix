{ rustPlatform, lib }:
rustPlatform.buildRustPackage {
  pname = "xvblade";
  version = "0.1.0";
  src = lib.cleanSource ./..;
  cargoLock.lockFile = ../Cargo.lock;
  meta = {
    description = "Read-only ATA-over-Ethernet target exporting a directory of ISOs";
    mainProgram = "xvblade";
    license = lib.licenses.gpl3Plus;
    platforms = lib.platforms.linux;
  };
}
