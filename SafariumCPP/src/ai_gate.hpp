#pragma once
#include "ai_gate_transport.hpp"
#include "json_lite.hpp"
#include <functional>
#include <map>
#include <vector>

namespace safarium {

class AIGate : public std::enable_shared_from_this<AIGate> {
public:
    enum class Policy { Ask, ApprovedOnly, AllowAll };
    struct ApprovedClient {
        std::string key,name,executable,app;
        double approvedAt=0,lastUsed=0;
    };
    struct TabMetadata {
        uint64_t key=0;
        std::string title,origin;
        bool active=false,loading=false;
    };
    struct WindowMetadata {
        uint64_t key=0;
        bool front=false;
        std::vector<TabMetadata> tabs;
    };
    struct Consent {
        std::string name,executable,app;
    };
    using Decide=std::function<void(bool allowed,bool always)>;
    using Prompt=std::function<bool(const Consent&,Decide)>;
    using List=std::function<std::vector<WindowMetadata>()>;

    AIGate();
    ~AIGate();
    void setOnRequest(std::function<void()> cb) { server_.setOnRequest(std::move(cb)); }
    void start();
    void stop();
    void tick(const List&,const Prompt&);
    bool enabled() const {return enabled_;}
    bool running() const {return server_.running();}
    Policy policy() const{return policy_;}
    bool setEnabled(bool);
    bool setPolicy(Policy);
    const std::vector<ApprovedClient>& approved()const{return approved_;}
    bool revoke(const std::string& key);
    bool revokeAll();
    void disconnectAll();
    size_t connectedCount()const{return sessions_.size();}
    bool connected(const std::string& key)const;
    std::string instructions()const;
private:
    struct Session {
        std::string token,key,name,executable,app;
        uint64_t pid=0;
        double lastUsed=0;
    };
    AIGateServer server_;
    std::filesystem::path settings_;
    bool enabled_=true,started_=false;
    Policy policy_=Policy::Ask;
    std::vector<ApprovedClient> approved_;
    std::map<std::string,Session> sessions_;
    std::map<uint64_t,std::string> windowIDs_;
    std::map<std::pair<uint64_t,uint64_t>,std::string> tabIDs_;
    uint64_t nextWindow_=1,nextTab_=1,consentGeneration_=0;
    std::shared_ptr<AIGateRequest> approval_;
    std::string manual()const;
    bool persist();
    void connect(std::shared_ptr<AIGateRequest>,const Prompt&);
    void grant(std::shared_ptr<AIGateRequest>,std::string key,bool always);
    void dispatch(std::shared_ptr<AIGateRequest>,const List&,const Prompt&);
    AIGateResponse list(const List&,bool json);
};

} // namespace safarium
