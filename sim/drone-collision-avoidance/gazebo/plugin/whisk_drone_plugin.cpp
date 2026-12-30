// Native Gazebo Harmonic (gz-sim8) Per-Drone WhiskDB Model Plugin
// Drives Open Robotics X3 UAV via official `gz-sim-multicopter-motor-model-system`
// AND implements real per-rotor propeller shatter damage via `gz-sim-contact-system`!
//
// Strict separation:
//   1. Each drone <model> opens its OWN dedicated Binary TCP socket to WhiskDB.
//   2. Reads ONLY its live Gazebo WorldPose (x, y, z, qw, qx, qy, qz, sim_t).
//   3. Sends raw pose to WhiskDB (`drone_sim::report_pose`), receives 4 motor thrusts [N].
//   4. Converts thrusts to rotor angular velocities omega = sqrt(T / motorConstant),
//      zeroes any physically shattered propeller, and writes directly to
//      `gz::sim::components::Actuators` for Gazebo's official MulticopterMotorModel.

#include <gz/common/Console.hh>
#include <gz/math/Pose3.hh>
#include <gz/msgs/actuators.pb.h>
#include <gz/msgs/contacts.pb.h>
#include <gz/msgs/empty.pb.h>
#include <gz/plugin/Register.hh>
#include <gz/sim/Link.hh>
#include <gz/sim/Model.hh>
#include <gz/sim/System.hh>
#include <gz/sim/Util.hh>
#include <gz/sim/components/Actuators.hh>
#include <gz/sim/components/Pose.hh>
#include <gz/transport/Node.hh>

#include <atomic>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace whisk {

namespace {

constexpr double kMotorConstant = 8.54858e-06;  // Official Gazebo X3 UAV k_f (N / (rad/s)^2)
constexpr double kMaxRotorVel   = 1350.0;       // rad/s (~15.5 N max per rotor)
constexpr uint8_t kOpWhiskCall  = 0x21;

#pragma pack(push, 1)
struct ReportPoseArgs {
    uint64_t id;
    float x, y, z;
    float qw, qx, qy, qz;
    float sim_t;
};

struct MotorCommand {
    float m0, m1, m2, m3;
    uint32_t status;
    float nearest_dist;
    float cmd_x;
    float cmd_y;
};
#pragma pack(pop)

static_assert(sizeof(ReportPoseArgs) == 40);
static_assert(sizeof(MotorCommand) == 32);

inline void WriteBe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

inline uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline uint16_t ReadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline void AppendWbinStr(std::vector<uint8_t>& out, const std::string& s) {
    const uint32_t n = static_cast<uint32_t>(s.size());
    const size_t pos = out.size();
    out.resize(pos + 4 + n);
    std::memcpy(out.data() + pos, &n, 4);
    if (n > 0) std::memcpy(out.data() + pos + 4, s.data(), n);
}

bool SendAll(int fd, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool RecvExact(int fd, uint8_t* data, size_t len) {
    size_t got = 0;
    while (got < len) {
        const ssize_t n = ::recv(fd, data + got, len - got, 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

int ConnectTcp(const std::string& host, uint16_t port) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    const std::string port_s = std::to_string(port);
    if (::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res) != 0 || !res) {
        return -1;
    }
    int fd = -1;
    for (auto* p = res; p != nullptr; p = p->ai_next) {
        fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;
        int flag = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
        if (::connect(fd, p->ai_addr, p->ai_addrlen) == 0) {
            break;
        }
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    return fd;
}

inline double ThrustToOmega(double thrust_n) {
    if (thrust_n <= 0.0) return 0.0;
    const double w = std::sqrt(thrust_n / kMotorConstant);
    return std::min(w, kMaxRotorVel);
}

} // namespace

class WhiskDronePlugin
    : public gz::sim::System,
      public gz::sim::ISystemConfigure,
      public gz::sim::ISystemReset,
      public gz::sim::ISystemPreUpdate {
public:
    ~WhiskDronePlugin() override {
        if (sock_fd_ >= 0) {
            ::close(sock_fd_);
            sock_fd_ = -1;
        }
    }

    void Configure(const gz::sim::Entity& entity,
                   const std::shared_ptr<const sdf::Element>& sdf,
                   gz::sim::EntityComponentManager& ecm,
                   gz::sim::EventManager&) override {
        model_ = gz::sim::Model(entity);
        if (!model_.Valid(ecm)) {
            gzerr << "[WhiskDronePlugin] Must be attached to a valid model.\n";
            return;
        }

        if (sdf->HasElement("drone_id")) drone_id_ = sdf->Get<uint64_t>("drone_id");
        if (sdf->HasElement("whisk_host")) host_ = sdf->Get<std::string>("whisk_host");
        if (sdf->HasElement("whisk_port")) port_ = static_cast<uint16_t>(sdf->Get<uint32_t>("whisk_port"));
        if (sdf->HasElement("module_name")) module_name_ = sdf->Get<std::string>("module_name");
        if (sdf->HasElement("ctrl_hz")) {
            const double hz = sdf->Get<double>("ctrl_hz");
            if (hz > 1.0) ctrl_period_s_ = 1.0 / hz;
        }
        if (sdf->HasElement("link_name")) link_name_ = sdf->Get<std::string>("link_name");

        const auto link_entity = model_.LinkByName(ecm, link_name_);
        if (link_entity == gz::sim::kNullEntity) {
            gzerr << "[WhiskDronePlugin] Drone " << drone_id_ << " link '" << link_name_ << "' not found.\n";
            return;
        }
        link_ = gz::sim::Link(link_entity);
        model_name_ = model_.Name(ecm);

        // Advertise official MulticopterMotorModel actuator topic: /<model>/gazebo/command/motor_speed
        const std::string motor_topic = "/" + model_name_ + "/gazebo/command/motor_speed";
        motor_pub_ = gz_node_.Advertise<gz::msgs::Actuators>(motor_topic);

        // Subscribe to Gazebo ContactSystem's exact per-rotor & fuselage contact topics
        const std::string pfx = "/world/whiskdb_x3_drone_swarm/model/" + model_name_ + "/link/";
        for (size_t i = 0; i < 4; ++i) {
            prop_intact_[i].store(true, std::memory_order_relaxed);
            const std::string ctopic = pfx + "X3/rotor_" + std::to_string(i) + "/sensor/r" + std::to_string(i) + "_contact/contact";
            gz_node_.Subscribe<gz::msgs::Contacts>(
                ctopic, [this, i](const gz::msgs::Contacts& msg) { this->OnRotorContact(i, msg); });
        }
        const std::string btopic = pfx + "X3/base_link/sensor/base_contact/contact";
        gz_node_.Subscribe<gz::msgs::Contacts>(
            btopic, [this](const gz::msgs::Contacts& msg) { this->OnBaseContact(msg); });

        // Subscribe to explicit scenario reset topic so all propellers repair immediately
        gz_node_.Subscribe<gz::msgs::Empty>(
            "/whisk/reset", [this](const gz::msgs::Empty&) { this->RepairAllRotors(); });

        // Pre-build WhiskCall payload prefix: [str module][str "report_pose"][u32 args_len=40]
        call_prefix_.clear();
        AppendWbinStr(call_prefix_, module_name_);
        AppendWbinStr(call_prefix_, "report_pose");
        const uint32_t args_len = static_cast<uint32_t>(sizeof(ReportPoseArgs));
        const size_t pos = call_prefix_.size();
        call_prefix_.resize(pos + 4);
        std::memcpy(call_prefix_.data() + pos, &args_len, 4);

        // Initial hover thrust for X3 UAV (1.52 kg * 9.81 / 4 = 3.7278 N)
        last_cmd_ = MotorCommand{3.7278f, 3.7278f, 3.7278f, 3.7278f, 0u, 99.0f, 0.0f, 0.0f};

        EnsureConnected();
        configured_ = true;
    }

    void Reset(const gz::sim::UpdateInfo&,
               gz::sim::EntityComponentManager&) override {
        RepairAllRotors();
        last_ctrl_t_ = -1.0;
        last_sim_t_.store(0.0, std::memory_order_relaxed);
        last_cmd_ = MotorCommand{3.7278f, 3.7278f, 3.7278f, 3.7278f, 0u, 99.0f, 0.0f, 0.0f};
    }

    void PreUpdate(const gz::sim::UpdateInfo& info,
                   gz::sim::EntityComponentManager& ecm) override {
        if (!configured_ || info.paused) return;

        const double sim_t = std::chrono::duration<double>(info.simTime).count();
        const double prev_t = last_sim_t_.exchange(sim_t, std::memory_order_relaxed);
        if (sim_t + 1e-4 < prev_t) {
            // World time jumped backward (reset): repair all propellers & re-sync controller
            RepairAllRotors();
            last_ctrl_t_ = -1.0;
            last_cmd_ = MotorCommand{3.7278f, 3.7278f, 3.7278f, 3.7278f, 0u, 99.0f, 0.0f, 0.0f};
        }

        // 1. Read exact live 3D world pose from Gazebo DART state (traversing model->link parent chain)
        const auto pose = gz::sim::worldPose(link_.Entity(), ecm);

        // On very first tick, wait briefly for ZMQ discovery with MulticopterMotorModel so tick 0 isn't dropped
        if (last_ctrl_t_ < 0.0) {
            for (int w = 0; w < 50 && !motor_pub_.HasConnections(); ++w) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }

        // 2. Control tick at ctrl_hz: send ONLY live pose to WhiskDB -> receive 4 motor thrusts [N]
        if (last_ctrl_t_ < 0.0 || (sim_t - last_ctrl_t_) >= (ctrl_period_s_ - 1e-6)) {
            last_ctrl_t_ = sim_t;
            ReportPoseArgs args{};
            args.id = drone_id_;
            args.x = static_cast<float>(pose.Pos().X());
            args.y = static_cast<float>(pose.Pos().Y());
            args.z = static_cast<float>(pose.Pos().Z());
            args.qw = static_cast<float>(pose.Rot().W());
            args.qx = static_cast<float>(pose.Rot().X());
            args.qy = static_cast<float>(pose.Rot().Y());
            args.qz = static_cast<float>(pose.Rot().Z());
            args.sim_t = static_cast<float>(sim_t);

            CallWhiskReportPose(args);

            // 3. Publish rotor speeds [rad/s] to Gazebo's official MulticopterMotorModel!
            //    X3 rotor mapping: rotor_0=FR(m1), rotor_1=RL(m3), rotor_2=FL(m0), rotor_3=RR(m2)
            const std::array<double, 4> x3_thrusts = {
                static_cast<double>(last_cmd_.m1),
                static_cast<double>(last_cmd_.m3),
                static_cast<double>(last_cmd_.m0),
                static_cast<double>(last_cmd_.m2),
            };
            gz::msgs::Actuators act_msg;
            for (size_t k = 0; k < 4; ++k) {
                const bool ok = prop_intact_[k].load(std::memory_order_relaxed);
                act_msg.add_velocity(ok ? ThrustToOmega(x3_thrusts[k]) : 0.0);
            }
            motor_pub_.Publish(act_msg);
        }
    }

private:
    void RepairAllRotors() {
        for (size_t i = 0; i < 4; ++i) {
            prop_intact_[i].store(true, std::memory_order_relaxed);
        }
        midair_logged_.store(false, std::memory_order_relaxed);
    }

    void ShatterRotor(size_t idx, const std::string& hit_reason) {
        if (idx >= 4) return;
        bool expected = true;
        if (!prop_intact_[idx].compare_exchange_strong(expected, false)) return;
        static constexpr const char* kNames[4] = {"rotor_0(FR)", "rotor_1(RL)", "rotor_2(FL)", "rotor_3(RR)"};
        std::cout << "[GAZEBO PROP SHATTER t=" << last_sim_t_.load(std::memory_order_relaxed)
                  << "s] drone_" << drone_id_ << " " << kNames[idx]
                  << " SHATTERED (hit=" << hit_reason
                  << ") -> motor speed locked to 0 rad/s!" << std::endl;
    }

    void OnRotorContact(size_t idx, const gz::msgs::Contacts& msg) {
        if (msg.contact_size() == 0) return;
        const auto& c = msg.contact(0);
        const std::string n1 = c.collision1().name();
        const std::string n2 = c.collision2().name();
        const std::string other = (n1.find(model_name_) == std::string::npos) ? n1 : n2;
        // Ignore self-contacts if any
        if (other.find(model_name_) != std::string::npos) return;
        ShatterRotor(idx, other.empty() ? "obstacle" : other);
    }

    void OnBaseContact(const gz::msgs::Contacts& msg) {
        for (int ci = 0; ci < msg.contact_size(); ++ci) {
            const auto& c = msg.contact(ci);
            const std::string n1 = c.collision1().name();
            const std::string n2 = c.collision2().name();
            const bool drone_hit =
                (n1.find("drone_") != std::string::npos &&
                 n2.find("drone_") != std::string::npos &&
                 n1.substr(0, n1.find(':')) != n2.substr(0, n2.find(':')));
            if (drone_hit) {
                bool expected = false;
                if (midair_logged_.compare_exchange_strong(expected, true)) {
                    std::cout << "[GAZEBO COLLISION t=" << last_sim_t_.load(std::memory_order_relaxed)
                              << "s] Mid-air impact on " << model_name_
                              << " (" << n1 << " <-> " << n2 << ")" << std::endl;
                }
                ShatterRotor(0, "midair_body_smash");
                ShatterRotor(2, "midair_body_smash");
            }
        }
    }

    bool EnsureConnected() {
        if (sock_fd_ >= 0) return true;
        sock_fd_ = ConnectTcp(host_, port_);
        if (sock_fd_ < 0) {
            gzerr << "[WhiskDronePlugin] Drone " << drone_id_
                  << " failed to connect to WhiskDB at " << host_ << ":" << port_ << "\n";
            return false;
        }
        return true;
    }

    void CallWhiskReportPose(const ReportPoseArgs& args) {
        if (!EnsureConnected()) return;

        ++req_id_;
        const uint32_t body_len = static_cast<uint32_t>(5 + call_prefix_.size() + sizeof(ReportPoseArgs));
        tx_buf_.resize(4 + body_len);
        WriteBe32(tx_buf_.data(), body_len);
        WriteBe32(tx_buf_.data() + 4, req_id_);
        tx_buf_[8] = kOpWhiskCall;
        std::memcpy(tx_buf_.data() + 9, call_prefix_.data(), call_prefix_.size());
        std::memcpy(tx_buf_.data() + 9 + call_prefix_.size(), &args, sizeof(ReportPoseArgs));

        if (!SendAll(sock_fd_, tx_buf_.data(), tx_buf_.size())) {
            ::close(sock_fd_);
            sock_fd_ = -1;
            return;
        }

        while (true) {
            uint8_t len_hdr[4];
            if (!RecvExact(sock_fd_, len_hdr, 4)) {
                ::close(sock_fd_);
                sock_fd_ = -1;
                return;
            }
            const uint32_t rlen = ReadBe32(len_hdr);
            rx_buf_.resize(rlen);
            if (!RecvExact(sock_fd_, rx_buf_.data(), rlen)) {
                ::close(sock_fd_);
                sock_fd_ = -1;
                return;
            }
            if (rlen < 11) continue;
            const uint32_t rid = ReadBe32(rx_buf_.data());
            if (rid == 0) continue;
            const uint16_t status = ReadBe16(rx_buf_.data() + 4);
            if (status == 0 && rlen >= 11 + sizeof(MotorCommand)) {
                std::memcpy(&last_cmd_, rx_buf_.data() + 11, sizeof(MotorCommand));
            }
            return;
        }
    }

    gz::sim::Model model_{gz::sim::kNullEntity};
    gz::sim::Link link_{gz::sim::kNullEntity};
    std::string model_name_{"drone_1"};
    gz::transport::Node gz_node_;
    gz::transport::Node::Publisher motor_pub_;
    std::atomic<bool> midair_logged_{false};
    std::atomic<double> last_sim_t_{0.0};
    std::array<std::atomic<bool>, 4> prop_intact_;

    uint64_t drone_id_{1};
    std::string host_{"127.0.0.1"};
    uint16_t port_{8080};
    std::string module_name_{"drone_sim"};
    std::string link_name_{"X3/base_link"};
    double ctrl_period_s_{0.02};
    double last_ctrl_t_{-1.0};
    bool configured_{false};

    int sock_fd_{-1};
    uint32_t req_id_{0};
    std::vector<uint8_t> call_prefix_;
    std::vector<uint8_t> tx_buf_;
    std::vector<uint8_t> rx_buf_;
    MotorCommand last_cmd_{};
};

} // namespace whisk

GZ_ADD_PLUGIN(
    whisk::WhiskDronePlugin,
    gz::sim::System,
    whisk::WhiskDronePlugin::ISystemConfigure,
    whisk::WhiskDronePlugin::ISystemReset,
    whisk::WhiskDronePlugin::ISystemPreUpdate)

GZ_ADD_PLUGIN_ALIAS(whisk::WhiskDronePlugin, "whisk::WhiskDronePlugin")
