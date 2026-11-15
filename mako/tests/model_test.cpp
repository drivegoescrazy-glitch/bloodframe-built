#include "model.hpp"
#include <iostream>
#include <chrono>
#include <limits>
#include <string>

using namespace Bloodframe::Mako;
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
int main(int argc,char** argv) {
    try {
        require(argc==2,"expected verified model directory");
        require(sha256({})=="e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855","SHA-256 empty vector");
        const std::array<uint8_t,3> abc{'a','b','c'};
        require(sha256(abc)=="ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad","SHA-256 abc vector");
        const auto source=std::filesystem::path(argv[1]);
        const auto model=readModel(source);
        require(model.weights.size()==211 && model.transport.size()==6103,"released model shape");
        require(std::abs(model.weights[0]-(-0.0848281979560852f))<0.00001f,"weight order");
        auto bytes=readFile(source/"weights.bin",1024);
        const auto temp=std::filesystem::temp_directory_path()/std::filesystem::path("bloodframe-mako-model-"+std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
        struct Cleanup {std::filesystem::path path;~Cleanup(){std::filesystem::remove_all(path);}} cleanup{temp};
        std::filesystem::create_directories(temp);
        std::filesystem::copy_file(source/"transport.spv",temp/"transport.spv");
        auto fails=[&](std::vector<uint8_t> data) {
            {std::ofstream f(temp/"weights.bin",std::ios::binary);f.write(reinterpret_cast<const char*>(data.data()),data.size());}
            try{(void)readModel(temp);}catch(const std::exception&){return;}
            throw std::runtime_error("accepted malformed weights");
        };
        for(size_t length:{size_t(1),size_t(12),size_t(41),size_t(777),size_t(913)})fails({bytes.begin(),bytes.begin()+length});
        auto bad=bytes;bad[0]=0;fails(bad);
        bad=bytes;bad[8]=3;fails(bad);
        bad=bytes;bad[16]='x';fails(bad);
        bad=bytes;bad[25]=23;fails(bad);
        bad=bytes;bad[41]=0;bad[42]=0;bad[43]=0xc0;bad[44]=0x7f;fails(bad);
        bad=bytes;bad.push_back(0);fails(bad);
        bad=bytes;bad[44]^=1;fails(bad);
        {std::ofstream f(temp/"weights.bin",std::ios::binary);f.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());}
        auto shader=readFile(source/"transport.spv",1u<<20);shader.back()^=1;
        {std::ofstream f(temp/"transport.spv",std::ios::binary);f.write(reinterpret_cast<const char*>(shader.data()),shader.size());}
        bool rejected=false;try{(void)readModel(temp);}catch(...){rejected=true;}require(rejected,"changed shader accepted");
        std::cout<<"MAKO-FG package: valid release; SHA-256 vectors, 12 malformed weight payloads and changed shader rejected\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
