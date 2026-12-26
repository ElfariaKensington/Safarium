#include "ai_gate.hpp"
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>

using namespace safarium;
using namespace std::chrono_literals;
namespace fs=std::filesystem;

int main() {
    auto directory=fs::temp_directory_path();
#ifndef _WIN32
    directory="/tmp";
#endif
    directory/="safarium-gate-test-"+aiGateToken().substr(0,12);
    if(!fs::create_directory(directory))return 1;
#ifdef _WIN32
    _putenv_s("SAFARIUM_AI_DIR",directory.string().c_str());
#else
    setenv("SAFARIUM_AI_DIR",directory.string().c_str(),1);
#endif
    auto gate=std::make_shared<AIGate>();
    gate->start();
    auto finish=[&](int result) {gate->stop();fs::remove_all(directory);return result;};
    if(!gate->running())return finish(2);
    Json discovery;
    if(!Json::loadFile((directory/"gate.json").string(),discovery))return finish(3);
    auto endpoint=discovery.get("endpoint").asString();
    const auto fullTitle=std::string(76,'a')+"🌍";
    const auto shortTitle=std::string(79,'b');
    const AIGate::List tabs=[&] {return std::vector<AIGate::WindowMetadata>{{1,true,{
        {7,fullTitle+" more","https://example.test",true,false},
        {8,shortTitle+"é","https://other.test",false,false}}}};};
    bool prompted=false;
    const AIGate::Prompt consent=[&](const auto&,auto decide){prompted=true;decide(true,true);return true;};
    auto request=[&](std::string command,std::string token={}) {
        auto work=std::async(std::launch::async,[&,command,token]{return aiLocalRequest(endpoint,command,"Fixture",token,command=="tabs");});
        const auto deadline=std::chrono::steady_clock::now()+5s;
        while(work.wait_for(5ms)!=std::future_status::ready) {
            if(std::chrono::steady_clock::now()>deadline){gate->stop();break;}
            gate->tick(tabs,consent);
        }
        return work.get();
    };
    auto connected=request("connect");
    if(!connected||connected->status!=200||!prompted||gate->approved().size()!=1||!connected->body.starts_with("token "))return finish(4);
    const auto token=connected->body.substr(6,48);
    auto listed=request("tabs",token);
    if(!listed||listed->status!=200||listed->body.find("https://example.test")==std::string::npos)return finish(5);
    Json response;
    if (!Json::parse(listed->body, response) || response.get("windows").aval.size()!=1) return finish(9);
    const auto& items=response.get("windows").aval.front().get("tabs").aval;
    if(items.size()!=2 || items[0].get("title").sval!=fullTitle || items[1].get("title").sval!=shortTitle) {
        std::cerr<<"Tab titles must end on a complete UTF-8 character\n";
        return finish(10);
    }
    if(!gate->revokeAll()||gate->connectedCount()!=0)return finish(6);
    auto revoked=request("tabs",token);
    if(!revoked||revoked->status!=401)return finish(7);
    gate->stop();
    if(fs::exists(directory/"gate.json"))return finish(8);
    return finish(0);
}
