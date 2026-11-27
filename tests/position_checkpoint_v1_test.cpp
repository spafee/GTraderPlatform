#include <gtrader/positions/durable_position_checkpoint_v1.hpp>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader::positions;
  std::string pattern="/tmp/gtrader-position-checkpoint-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto path=dir/"position.gpc";
  PositionSnapshotTokenV2 token;
  token.manifest_generation=1;
  token.manifest_device=2; token.manifest_inode=3;
  token.oms_device=4; token.oms_inode=5; token.oms_size=100;
  token.sources.push_back({{1,10,20,30},6,7,10,10,1,0,0,0,false});
  token.sources.push_back({{1,11,21,31},8,9,11,10,1,900,12,13,true});
  {
    DurablePositionCheckpointV1 checkpoint(path,42);
    assert(checkpoint.healthy() && !checkpoint.current());
    assert(checkpoint.record_after_projection_persisted(1,token));
    assert(checkpoint.current()->token.sources.size()==2);
    assert(!checkpoint.record_after_projection_persisted(2,token));
    auto regressed=token;
    regressed.sources[0].durable_sequence=9;
    assert(!checkpoint.record_after_projection_persisted(1,regressed));
    auto advanced=token;
    advanced.oms_size=120;
    advanced.sources[0].durable_sequence=12;
    advanced.sources[0].classified_sequence=12;
    assert(checkpoint.record_after_projection_persisted(1,advanced));
    token=advanced;
  }
  {
    DurablePositionCheckpointV1 checkpoint(
        path,42,PositionCheckpointOpenModeV1::RecoverExisting);
    assert(checkpoint.healthy() && checkpoint.current());
    assert(checkpoint.current()->token.oms_size==120);
    assert(checkpoint.current()->token.sources[0].durable_sequence==12);
  }
  {
    std::ofstream tail(path,std::ios::binary|std::ios::app);
    tail.write("GPC",3);
  }
  {
    DurablePositionCheckpointV1 checkpoint(
        path,42,PositionCheckpointOpenModeV1::RecoverExisting);
    assert(checkpoint.healthy() && checkpoint.current());
    assert(checkpoint.current()->token.oms_size==120);
  }
  {
    DurablePositionCheckpointV1 wrong(
        path,43,PositionCheckpointOpenModeV1::RecoverExisting);
    assert(!wrong.healthy());
    assert(wrong.status()==PositionCheckpointStatusV1::Corrupt);
  }
  {
    std::ofstream tail(path,std::ios::binary|std::ios::app);
    const char bad[8]={'G','P','C','1',0,0,0,0};
    tail.write(bad,8);
  }
  {
    DurablePositionCheckpointV1 corrupt(
        path,42,PositionCheckpointOpenModeV1::RecoverExisting);
    assert(!corrupt.healthy());
    assert(corrupt.status()==PositionCheckpointStatusV1::Corrupt);
  }
  const auto incomplete=dir/"incomplete.gpc";
  {
    std::ofstream first(incomplete,std::ios::binary);
    first.write("GPC",3);
  }
  {
    DurablePositionCheckpointV1 missing(
        incomplete,42,PositionCheckpointOpenModeV1::RecoverExisting);
    assert(!missing.healthy());
    assert(std::filesystem::file_size(incomplete)==3);
  }
  const auto replaced=dir/"replaced.gpc";
  {
    DurablePositionCheckpointV1 checkpoint(replaced,42);
    assert(checkpoint.healthy());
    assert(checkpoint.record_after_projection_persisted(1,token));
    std::filesystem::rename(replaced,dir/"original.gpc");
    std::filesystem::copy_file(dir/"original.gpc",replaced);
    assert(!checkpoint.record_after_projection_persisted(1,token));
    assert(!checkpoint.healthy());
  }
  const auto checksum_path=dir/"checksum.gpc";
  {
    DurablePositionCheckpointV1 checkpoint(checksum_path,42);
    assert(checkpoint.healthy());
    assert(checkpoint.record_after_projection_persisted(1,token));
  }
  {
    const int fd=::open(checksum_path.c_str(),O_RDWR);
    assert(fd>=0);
    char changed{};
    assert(::pread(fd,&changed,1,32)==1);
    changed^=1;
    assert(::pwrite(fd,&changed,1,32)==1);
    assert(::fsync(fd)==0);
    ::close(fd);
  }
  {
    DurablePositionCheckpointV1 corrupt(
        checksum_path,42,PositionCheckpointOpenModeV1::RecoverExisting);
    assert(!corrupt.healthy());
    assert(corrupt.status()==PositionCheckpointStatusV1::Corrupt);
  }
  std::filesystem::remove_all(dir);
}
