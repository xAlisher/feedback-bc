{
  description = "feedback_core: the Basecamp Feedback app's core module (node, seal, send, RLN, the Desk allocator's feedback-pow auth vector)";

  nixConfig = {
    extra-substituters = [ "https://cache.nix.logos.co/public" ];
    extra-trusted-public-keys = [ "public:l4HrXgL4nw246+LBh2SOJyhz64BoGegOYLheT/iIAPU=" ];
  };

  inputs = {
    # Pinned: the builder rev logos-blockchain-ui and rln_ui build with (runs on Basecamp 0.4.x). It
    # brings its own logos-cpp-sdk (3bf5365c); the old raw-CMake pin (02baa918) predates the 0.4 host.
    logos-module-builder.url = "github:logos-co/logos-module-builder/a648b359eea0ac15f9928be825f3842caf5b1c13";
    # delivery_module and rln_module contracts come from contracts/*.lidl (dependency_overrides).
  };

  outputs = inputs@{ logos-module-builder, ... }:
    logos-module-builder.lib.mkLogosModule {
      src = ./.;
      configFile = ./metadata.json;
      flakeInputs = inputs;
      excludeSystems = [ "x86_64-windows" ];
    };
}
