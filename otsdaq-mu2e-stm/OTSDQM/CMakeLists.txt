cet_build_plugin(STMDQMJsonProducer art::module
  REG_SOURCE
    STMDQMJsonProducer_module.cc
  LIBRARIES REG
  art_root_io::TFileService_service
  artdaq-core-mu2e::Data
)

cet_build_plugin(STMSpectrumProducer art::module
  REG_SOURCE
    STMSpectrumProducer_module.cc
  LIBRARIES REG
  artdaq-core-mu2e::Data
)

install_headers()
install_source()
