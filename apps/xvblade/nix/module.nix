{ config, lib, pkgs, ... }:
let cfg = config.services.xvblade;
in {
  imports = [
    (lib.mkRemovedOptionModule [ "services" "xvblade" "interface" ] "xvblade serves over UDP only: remove it, and set openFirewall.")
  ];

  options.services.xvblade = {
    enable = lib.mkEnableOption "xvblade ISO server";
    package = lib.mkOption { type = lib.types.package; };
    port = lib.mkOption {
      type = lib.types.port;
      default = 28842;
      description = "UDP port.";
    };
    openFirewall = lib.mkOption {
      type = lib.types.bool;
      default = false;
      description = "Open the UDP port in the firewall.";
    };
    isoDir = lib.mkOption {
      type = lib.types.path;
      example = "/srv/xbox/iso";
      description = "Directory whose *.iso files are exported, one AoE target each.";
    };
    shelf = lib.mkOption {
      type = lib.types.ints.between 0 65534;
      default = 0;
      description = "First AoE shelf number (255 images per shelf).";
    };
    verbose = lib.mkOption { type = lib.types.bool; default = false; };
  };

  config = lib.mkIf cfg.enable {
    networking.firewall.allowedUDPPorts = lib.mkIf cfg.openFirewall [ cfg.port ];
    systemd.services.xvblade = {
      description = "xvblade ISO server";
      wantedBy = [ "multi-user.target" ];
      after = [ "network.target" ];
      serviceConfig = {
        ExecStart = lib.escapeShellArgs ([ (lib.getExe cfg.package) "-d" cfg.isoDir "-p" (toString cfg.port) "-s" (toString cfg.shelf) ]
          ++ lib.optional cfg.verbose "-v");
        Restart = "always";
        DynamicUser = true;
        CapabilityBoundingSet = [ "" ];
        ReadOnlyPaths = [ cfg.isoDir ];
        ProtectSystem = "strict";
        ProtectHome = "read-only";
        PrivateTmp = true;
        NoNewPrivileges = true;
        RestrictAddressFamilies = [ "AF_INET" "AF_UNIX" ];
        SystemCallFilter = [ "@system-service" ];
      };
    };
  };
}
