/*************************************************************************/
/*  Xania (M)ulti(U)ser(D)ungeon server source code                      */
/*  (C) 2026 Xania Development Team                                      */
/*  See merc.h and README for original copyrights                        */
/*************************************************************************/
#include "ArgParser.hpp"
#include "Char.hpp"
#include "CharExtraFlag.hpp"
#include "Descriptor.hpp"
#include "DescriptorList.hpp"
#include "Room.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <catch2/trompeloeil.hpp>

#include "MockMud.hpp"

extern void do_permit(Char *ch, ArgParser args);

using Catch::Matchers::ContainsSubstring;

namespace {

test::MockMud mock_mud{};
DescriptorList descriptors{};
Logger logger{descriptors};

// An immortal and a player standing in the same room, with a descriptor to read what the immortal is told.
struct Scene {
    Room room{};
    Char imm{mock_mud};
    Char player{mock_mud};
    Descriptor desc{0, mock_mud};
    Scene() {
        imm.name = "Thane";
        imm.level = 100;
        imm.pcdata = std::make_unique<PcData>();
        player.name = "Lyra";
        player.level = 20;
        player.pcdata = std::make_unique<PcData>();
        for (auto *ch : {&imm, &player}) {
            ch->in_room = &room;
            room.people.add_back(ch);
        }
        imm.desc = &desc;
        desc.character(&imm);
    }
    ~Scene() { room.people.clear(); }
    [[nodiscard]] std::string told() const { return desc.buffered_output(); }
};

}

TEST_CASE("permit") {
    ALLOW_CALL(mock_mud, logger()).LR_RETURN(logger);
    Scene scene;

    SECTION("with no argument asks whom") {
        do_permit(&scene.imm, ArgParser(""));
        CHECK_THAT(scene.told(), ContainsSubstring("Permit whom?"));
    }
    // Before the fix this read the first character of the empty name: debug builds aborted on the libstdc++ bounds
    // assertion, release builds read whatever byte followed it.
    SECTION("with an empty name asks whom") {
        do_permit(&scene.imm, ArgParser("''"));
        CHECK_THAT(scene.told(), ContainsSubstring("Permit whom?"));
    }
    SECTION("sets and removes the flag on a player in the room") {
        do_permit(&scene.imm, ArgParser("Lyra"));
        CHECK(scene.player.is_set_extra(CharExtraFlag::Permit));
        do_permit(&scene.imm, ArgParser("-Lyra"));
        CHECK(!scene.player.is_set_extra(CharExtraFlag::Permit));
    }
}
