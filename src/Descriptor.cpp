#include "Descriptor.hpp"
#include "Act.hpp"
#include "Char.hpp"
#include "Constants.hpp"
#include "Logging.hpp"
#include "PlayerActFlag.hpp"
#include "TimeInfoData.hpp"
#include "common/BitOps.hpp"
#include "common/mask_hostname.hpp"
#include "string_utils.hpp"

#include <fmt/format.h>

static const auto LobbyTimeoutMins = Minutes(2);

// Up to 5 characters
const char *short_name_of(DescriptorState state) {
    switch (state) {
    case DescriptorState::Playing: return "Play";
    case DescriptorState::GetName: return "Name";
    case DescriptorState::GetOldPassword: return "OldPw";
    case DescriptorState::ConfirmNewName: return "CnfNm";
    case DescriptorState::GetNewPassword: return "NewPw";
    case DescriptorState::ConfirmNewPassword: return "CnfNp";
    case DescriptorState::GetNewRace: return "GetNR";
    case DescriptorState::GetNewSex: return "GetNS";
    case DescriptorState::GetNewClass: return "GetNA";
    case DescriptorState::GetAlignment: return "GetAl";
    case DescriptorState::DefaultChoice: return "DefCh";
    case DescriptorState::Customize: return "Custm";
    case DescriptorState::ReadIMotd: return "Imotd";
    case DescriptorState::ReadMotd: return "Motd";
    case DescriptorState::BreakConnect: return "BrkCn";
    case DescriptorState::GetAnsi: return "Ansi";
    case DescriptorState::CircumventPassword: return "CPass";
    case DescriptorState::Disconnecting: return "Disc";
    case DescriptorState::DisconnectingNp: return "DiscN";
    case DescriptorState::Closed: return "Closd";
    }
    return "<UNK>";
}

// login_time_ always initialized to now() rather than reading from Mud.current_time() as doing so over-complicates
// testing, and there are no upsides.
Descriptor::Descriptor(uint32_t descriptor, Mud &mud) : channel_(descriptor), mud_(mud), login_time_(Clock::now()) {}

Descriptor::~Descriptor() {
    // Ensure we don't have anything pointing back at us. No messages here in case this is during shutdown.
    stop_snooping();
}

std::optional<std::string> Descriptor::pop_raw() {
    if (pending_commands_.empty())
        return std::nullopt;
    auto result = std::move(pending_commands_.front());
    pending_commands_.pop_front();
    return result;
}

std::optional<std::string> Descriptor::pop_incomm() {
    auto maybe_next = pop_raw();
    if (!maybe_next)
        return {};

    // Handle any backspace characters, newlines, or non-printing characters.
    auto next_line = sanitise_input(*maybe_next);

    if (next_line.size() > MAX_INPUT_LENGTH - 1) {
        write_direct("Line too long.\n\r");
        return {};
    }

    // Do '!' substitution.
    if (next_line[0] == '!')
        return last_command_;
    else {
        last_command_ = next_line;
        return next_line;
    }
}

void Descriptor::warn_spammer() {
    is_spammer_warned_ = true;
    write_direct("\n\r*** PUT A LID ON IT!!! ***\n\r");
}

bool Descriptor::is_in_lobby() const noexcept {
    return state_ == DescriptorState::GetName || state_ == DescriptorState::ConfirmNewName
           || state_ == DescriptorState::GetOldPassword || state_ == DescriptorState::GetNewPassword
           || state_ == DescriptorState::ConfirmNewPassword;
}

bool Descriptor::is_lobby_timeout_exceeded() const noexcept {
    return is_in_lobby() && std::chrono::duration_cast<Minutes>(mud_.current_time() - login_time_) >= LobbyTimeoutMins;
}

bool Descriptor::write_direct(std::string_view text) const {
    if (is_closed())
        return false;

    Packet p;
    p.type = PACKET_MESSAGE;
    p.channel = channel_;

    while (!text.empty()) {
        p.nExtra = std::min<uint32_t>(text.length(), PacketMaxPayloadSize);
        if (!mud_.send_to_doorman(&p, text.data()))
            return false;
        text = text.substr(p.nExtra);
    }
    return true;
}

void Descriptor::set_endpoint(uint32_t netaddr, uint16_t port, std::string_view raw_full_hostname) {
    netaddr_ = netaddr;
    port_ = port;
    raw_host_ = raw_full_hostname;
    masked_host_ = get_masked_hostname(raw_host_);
}

bool Descriptor::flush_output() noexcept {
    if (outbuf_.empty() || is_closed())
        return true;

    if (character_) {
        for (auto *snooper : snoop_by_) {
            snooper->write(character_->name);
            snooper->write("> ");
            snooper->write(outbuf_);
        }
    }

    auto result = write_direct(outbuf_);
    outbuf_.clear();
    return result;
}

void Descriptor::write(std::string_view message) noexcept {
    if (is_closed())
        return;
    // Initial \n\r if needed.
    if (outbuf_.empty() && !processing_command_)
        outbuf_ += "\n\r";

    if (outbuf_.size() + message.size() > MaxOutputBufSize) {
        mud_.logger().bug("Buffer overflow. Closing.");
        outbuf_.clear(); // Prevent a possible loop where close() might write some last few things to the socket.
        close();
        return;
    }

    outbuf_ += message;
}

void Descriptor::page_to(std::string_view page) noexcept {
    if (is_closed())
        return;

    page_outbuf_ = split_lines<decltype(page_outbuf_)>(page);
    // Drop trailing lines that are purely whitespace, so there's never a "[Hit Return to continue]" with nothing after
    // it.
    while (!page_outbuf_.empty() && ltrim(page_outbuf_.back()).empty())
        page_outbuf_.pop_back();
    show_next_page("");
}

void Descriptor::show_next_page(std::string_view input) noexcept {
    // Any non-empty input cancels pagination, as does having no associated character to send to.
    if (!ltrim(input).empty() || !character_) {
        page_outbuf_.clear();
        return;
    }

    for (auto line = 0; !page_outbuf_.empty() && line < character_->lines; ++line) {
        character_->send_to((page_outbuf_.front() + "\n\r").c_str());
        page_outbuf_.pop_front();
    }
}

bool Descriptor::try_start_snooping(Descriptor &other) {
    if (is_closed() || other.is_closed())
        return false;

    // If already snooping, early out (to prevent us complaining it's a "snoop loop".
    if (snooping_.count(&other) == 1)
        return true;

    struct SnoopLoopChecker {
        std::unordered_set<Descriptor *> already_seen;
        explicit SnoopLoopChecker(Descriptor *d) { already_seen.emplace(d); }
        bool snoops(Descriptor *d) {
            if (!already_seen.emplace(d).second)
                return true; // if we didn't add a new entry to the set, we hit a duplicate!
            return std::any_of(begin(d->snooping_), end(d->snooping_), [&](auto d) { return snoops(d); });
        }
    };
    SnoopLoopChecker slc(this);
    if (slc.snoops(&other))
        return false;

    other.snoop_by_.emplace(this);
    snooping_.emplace(&other);
    return true;
}

void Descriptor::stop_snooping(Descriptor &other) {
    other.snoop_by_.erase(this);
    snooping_.erase(&other);
}

void Descriptor::stop_snooping() {
    while (!snooping_.empty())
        stop_snooping(**snooping_.begin());
}

void Descriptor::close() noexcept {
    if (is_closed())
        return;

    (void)flush_output();
    while (!snoop_by_.empty()) {
        auto &snooper = *snoop_by_.begin();
        snooper->write(
            fmt::format("Your victim ({}) has left the game.\n\r", character_ ? character_->name : "unknown"));
        snooper->stop_snooping(*this);
    }
    stop_snooping();

    if (character_) {
        Duels::terminate_duel(character_, std::nullopt, "Your duel came to an end as your opponent disconnected.");
        mud_.logger().log_new(fmt::format("Closing link to {}.", character_->name).c_str(), CharExtraFlag::WiznetDebug,
                              (check_enum_bit(character_->act, PlayerActFlag::PlrWizInvis)
                               || check_enum_bit(character_->act, PlayerActFlag::PlrProwl))
                                  ? character_->get_trust()
                                  : 0);
        if (is_playing() || state_ == DescriptorState::Disconnecting) {
            act("$n has lost $s link.", character_);
            character_->desc = nullptr;
        }
        if (guest_) {
            guest_.reset();
        }
        character_ = nullptr;
        original_ = nullptr;
    } else {
        mud_.logger().log_new(fmt::format("Closing link to channel {}.", channel_).c_str(), CharExtraFlag::WiznetDebug,
                              100);
    }

    // If doorman didn't tell us to disconnect them, then tell doorman to kill the connection, else ack the disconnect.
    Packet p;
    if (state_ != DescriptorState::Disconnecting && state_ != DescriptorState::DisconnectingNp) {
        p.type = PACKET_DISCONNECT;
    } else {
        p.type = PACKET_DISCONNECT_ACK;
    }
    p.channel = channel_;
    p.nExtra = 0;
    mud_.send_to_doorman(&p, nullptr);

    state_ = DescriptorState::Closed;
}

void Descriptor::note_input(std::string_view char_name, std::string_view input) {
    if (snoop_by_.empty())
        return;
    auto snooped_msg = fmt::format("{}% {}\n\r", char_name, input);
    for (auto *snooper : snoop_by_)
        snooper->write(snooped_msg);
}

void Descriptor::do_switch(Char *victim) {
    if (is_closed())
        return;

    if (is_switched())
        throw std::runtime_error("Cannot switch if already switched");
    original_ = character_;
    character_ = victim;
    victim->desc = this;
    original_->desc = nullptr;
}

void Descriptor::do_return() {
    if (!is_switched() || is_closed())
        return;
    character_->desc = nullptr;
    original_->desc = this;
    character_ = original_;
    original_ = nullptr;
}

std::string Descriptor::login_time() const noexcept { return formatted_time(login_time_); }

void Descriptor::enter_lobby(std::unique_ptr<Char> guest) noexcept {
    guest_ = std::move(guest);
    guest_->desc = this;
    character_ = guest_.get();
}

void Descriptor::restart_lobby() noexcept {
    state(DescriptorState::GetName);
    if (guest_) {
        guest_.reset();
    }
    character(nullptr);
}

void Descriptor::reconnect_from_lobby(Char *existing_char) noexcept {
    state(DescriptorState::Playing);
    if (guest_) {
        guest_.reset();
    }
    character(existing_char);
    existing_char->desc = this;
    existing_char->idle_timer_ticks = 0;
    tell_doorman_logged_in(existing_char->name);
}

std::unique_ptr<Char> Descriptor::proceed_from_lobby() noexcept {
    state(DescriptorState::Playing);
    if (guest_)
        tell_doorman_logged_in(guest_->name);
    return std::move(guest_);
}

void Descriptor::tell_doorman_logged_in(const std::string &name) const noexcept {
    Packet p;
    p.type = PACKET_AUTHORIZED;
    p.channel = channel_;
    p.nExtra = name.size();
    mud_.send_to_doorman(&p, name.c_str());
}
