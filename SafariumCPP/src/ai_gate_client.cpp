#include "ai_gate_transport.hpp"
#include "json_lite.hpp"
#include <cstdlib>
#include <iostream>
#include <string>

int main(int argc,char** argv){
    using namespace safarium;
    std::string command=argc>1?argv[1]:"help";
    if(command!="help"&&command!="tabs"&&command!="windows"&&command!="whoami"&&command!="disconnect"){
        std::cerr<<"Available commands: help, tabs, windows, whoami, disconnect.\n";return 2;
    }
    std::string endpoint;
    if(const char* env=std::getenv("SAFARIUM_AI_SOCKET");env&&*env)endpoint=env;
    else {
        auto file=aiGateDirectory()/"gate.json";
        auto u=file.u8string();Json info;
        if(Json::loadFile(std::string(u.begin(),u.end()),info))endpoint=info.get("endpoint").asString();
    }
    if(endpoint.empty()){std::cerr<<"Safarium is not running or AI access is off (Settings > AI).\n";return 2;}
    const bool json=argc>2&&std::string(argv[2])=="format=json";
    std::string name="AI assistant";if(auto n=std::getenv("SAFARIUM_AI_NAME");n&&*n)name=n;
    if(command=="help"){
        auto response=aiLocalRequest(endpoint,"help",{}, {},false);
        if(!response){std::cerr<<"Connection failed.\n";return 2;}
        std::cout<<response->body<<'\n';return response->status==200?0:1;
    }
    auto connected=aiLocalRequest(endpoint,"connect",name,{},false);
    if(!connected||connected->status!=200||!connected->body.starts_with("token ")){
        std::cerr<<(connected?connected->body:"Connection failed.")<<'\n';return 1;
    }
    auto token=connected->body.substr(6,48);
    auto response=aiLocalRequest(endpoint,command,{},token,json);
    if(command!="disconnect")aiLocalRequest(endpoint,"disconnect",{},token,false);
    if(!response){std::cerr<<"Connection failed.\n";return 2;}
    std::cout<<response->body<<'\n';return response->status==200?0:1;
}
