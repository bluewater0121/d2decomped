// SPDX-License-Identifier: GPL-3.0-or-later
// ClientSession (session.hpp): input: the mouse, gamepads, local co-op seats and focus. The rest is in
// this directory.
#include "session.hpp"

#include <SDL3/SDL_timer.h>

#include "audio/audio.hpp"
#include "common.hpp"
#include "corpse_select.hpp"
#include "frontend/roster.hpp"
#include "input/gamepad.hpp"
#include "input/gamepad_map.hpp"
#include "input/hand_hold.hpp"
#include "input/hold_confirm.hpp"
#include "input/keyconfig.hpp"
#include "input/pad_hold.hpp"
#include "input/touch/input.hpp"
#include "internal.hpp"
#include "items/cursor.hpp"
#include "items/identify_prompt.hpp"
#include "items/item_use.hpp"
#include "load.hpp"
#include "near_players.hpp"
#include "panels/belt_popup.hpp"
#include "panels/controls.hpp"
#include "panels/panels.hpp"
#include "panels/party.hpp"
#include "panels/store.hpp"
#include "platform.hpp"
#include "render/ingame.hpp"
#include "scene.hpp"
#include "skills/pad.hpp"
#include "skills/tree.hpp"
#include "skills/tree_close.hpp"
#include "ui.hpp"

#include <ai/units.hpp>
#include <click_spot.hpp>
#include <combat.hpp>
#include <cues.hpp>
#include <d2s_items.hpp>
#include <gamedata.hpp>
#include <inventory.hpp>
#include <item_gen.hpp>
#include <item_text.hpp>
#include <level.hpp>
#include <level_ids.hpp>
#include <log.hpp>
#include <monsters.hpp>
#include <object_ids.hpp>
#include <object_sounds.hpp>
#include <rules.hpp>
#include <search_enemy.hpp>
#include <search_facing.hpp>
#include <search_walk.hpp>
#include <skills.hpp>
#include <wear.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <deque>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace d2d::client {

// This frame's commands from the mouse and keys; a skill's click goes through its own target
// search (FUN_00467880: near_pick, shift_pick, open_spot), its UseSkill naming the target's type.
auto ClientSession::input(const Mouse& mouse, bool over_ui) const -> std::vector<Command> {
        std::vector<Command> out;
        if (view.dead && (!view.ghost || view.all_dead)) {   // a click, once the death has played, respawns
            if (mouse.press_this_frame) out.push_back(cmd::Resurrect{});
            return out;
        }
        if (over_ui) return out;
        // Screen -> world: invert the iso projection around the player,
        // who sits at (kW/2, kViewY).
        const float iso_u = float(mouse.x - int(kScreenWidth) / 2) / (kIsoW / 2);
        const float iso_v = float(mouse.y - kViewY) / (kIsoH / 2);
        const float world_x = cam_x + (iso_u + iso_v) / 2, world_y = cam_y + (iso_v - iso_u) / 2;
        const int hovered_monster_index = hovered_monster();
        const bool live = hovered_monster_index >= 0 && view.monsters[std::size_t(hovered_monster_index)].alive();
        // A hand's skill at the cursor, at `unit` or the ground (-1): the press's FUN_004629a0 (left) /
        // FUN_00462ba0 (right), and a held frame's FUN_00462a20 / FUN_00462c20, all into FUN_004625b0.
        // The skill's own search may name one first (FUN_004621d0 -> FUN_00467880): SearchEnemyNear
        // on any click, and it alone (near_pick); else with no unit there and shift (stand still)
        // held, or for the right button, SearchEnemyXY (shift_pick), then SearchOpenXY. The command says shift was held.
        // None of them runs unless the skill can go now (FUN_004d9fc0 0: View::hand_status), nor on a
        // held frame of the left hand without shift while the player walks (FUN_00467880's first
        // gate: flags 8 and 1, FUN_00622d00; rules::skill_search_goes).
        // A hostile player under the cursor (View::OtherPlayer::hostile: relation bit 8), alive: the hand's
        // skill goes at them as at a monster, a unit of type 0 (the World strikes them: Fight::hit_player).
        const auto* hostile_player = hovered_npc <= -4000 && std::size_t(-4000 - hovered_npc) < view.others.size()
                                         ? &view.others[std::size_t(-4000 - hovered_npc)] : nullptr;
        if (hostile_player && (!hostile_player->hostile || hostile_player->dead || hostile_player->ghost)) hostile_player = nullptr;
        const auto use_hand = [&](bool left, int unit, bool held_frame = false, int unit_kind = 1) {
            const int skill = left ? skillbar.left : skillbar.right;
            const bool stand = function_held(keys::kStandStill);
            int unit_type = unit_kind;
            float at_x = world_x, at_y = world_y;
            const std::uint32_t flags = (held_frame ? d2d::rules::kClickHeld : d2d::rules::kClickPress) | (left ? d2d::rules::kClickLeft : 0) | (stand ? d2d::rules::kClickShift : 0);
            if (d2d::rules::skill_search_goes(flags, view.player.walking) && view.hand_status[left ? 0 : 1] == 0 && !near_pick(skill, unit, unit_type, at_x, at_y)) {
                if (unit < 0 && d2d::rules::search_near(flags, false)) unit = shift_pick(skill);   // shift, or the right button
                if (const auto spot = open_spot(skill, unit, world_x, world_y)) {   // off a wall, at the ground
                    std::tie(at_x, at_y) = *spot;
                    unit = -1;
                }
            }
            out.push_back(cmd::UseSkill{ skill, at_x, at_y, unit, left, left ? skillbar.left_item : skillbar.right_item, stand, unit_type });
        };
        // A held frame (hand_hold.hpp; FUN_00462930 lets it through). False: the left hand walks instead.
        const auto hold_hand = [&](bool left) {
            const int target = view.monster(click_target);
            switch (hand_hold::held(left, target >= 0 && view.monsters[std::size_t(target)].alive(), function_held(keys::kStandStill))) {
                case hand_hold::Held::kLatched: use_hand(left, click_target, true); return true;
                case hand_hold::Held::kSkill: use_hand(left, -1, true); return true;
                case hand_hold::Held::kWalk:  return false;
            }
            return false;
        };
        // The right press: Resurrect (co-op) takes the body nearest the click; any other skill goes at the cursor.
        const auto right_press = [&] {
            if (skillbar.right != kResurrectSkill && !live && hostile_player) use_hand(false, int(hostile_player->id), false, 0);
            else if (skillbar.right != kResurrectSkill) use_hand(false, live ? view.monsters[std::size_t(hovered_monster_index)].id : -1);
            else if (const auto* body = body_near(world_x, world_y, 1.5f)) out.push_back(cmd::UseSkill{ kResurrectSkill, body->x, body->y, body->id });
        };
        if (touch_enabled && last_device == touch::LastDevice::Touch) {
            // Touch stick and ground taps own locomotion; a leftover mouse packet must not click-to-walk.
            if (!(pad_field() && !touch_pointer.active)) return out;
            if (mouse.rpress_this_frame) right_press();
            return out;
        }
        // A walk on the ground (FUN_004623c0): in whole subtiles from the unit's,
        // the spot goes out to a least distance (3 a press, 4 held, 5 running;
        // rules::click_spot), and none goes on the unit's own subtile. The run
        // bit is the run key or toggle with stamina left (FUN_0044bec0,
        // FUN_00462d00), as the run button draws it.
        const auto ground_move = [&](bool press, std::vector<Command>& into) {
            const auto subtile = [](float cells) { return int(std::floor(cells * 5)); };
            const bool run = view.running && character.stats.values[d2d::d2s::kStamina] > 0;
            const std::uint32_t flags = (press ? d2d::rules::kClickPress : d2d::rules::kClickHeld) | (run ? d2d::rules::kClickRun : 0);
            const int click_x = subtile(world_x), click_y = subtile(world_y);
            const auto spot = d2d::rules::click_spot(subtile(view.player.x), subtile(view.player.y), click_x, click_y, flags);
            if (!spot) return;
            if (spot->x == click_x && spot->y == click_y) into.push_back(cmd::Move{ world_x, world_y, press });
            else into.push_back(cmd::Move{ (float(spot->x) + 0.5f) / 5.f, (float(spot->y) + 0.5f) / 5.f, press });   // the spot's subtile centre
        };
        if (view.ghost) {                                    // a ghost only walks
            if (mouse.press_this_frame || mouse.down) ground_move(mouse.press_this_frame, out);
            return out;
        }
        if (mouse.press_this_frame) {
            if (live) use_hand(true, view.monsters[std::size_t(hovered_monster_index)].id);
            else if (hostile_player) use_hand(true, int(hostile_player->id), false, 0);
            else if (hovered_ground() >= 0) out.push_back(cmd::Pickup{ view.ground[std::size_t(hovered_ground())].id });
            else if (hovered_npc >= 0 || (hovered_npc <= -2000 && hovered_npc > -2000 - int(d2d::game::World::kGamePortals)) || (hovered_npc <= -3000 && hovered_npc > -3016)
                     || (hovered_npc <= -4000 && hovered_npc > -4000 - int(view.others.size())))
                out.push_back(cmd::Interact{ hovered_npc });
            else if (function_held(keys::kStandStill)) use_hand(true, -1);   // 0x7a0664: no step, the skill there
            else ground_move(true, out);
        } else if (mouse.down) {                             // held: the attack goes on, else the walk re-aims
            if (!hold_hand(true) && !hold_interact)          // with an interact queued the hold does nothing (FUN_00462a20, LAB_00462b1d)
                ground_move(false, out);
        }
        if (mouse.rpress_this_frame) right_press();
        else if (mouse.rdown && right_hold && skillbar.right != kResurrectSkill) hold_hand(false);
        return out;
    }

// A shift-click at the ground with a SearchEnemyXY skill (Attack, Bash, Jab, Zeal...): game.exe's
// client first takes a monster on one of five spots about 3 subtiles from the player, its facing's
// way first (FUN_00467880 -> FUN_00467660, rules::search_enemy_xy; cursor-units.md "The skill's
// own target search"). A spot counts with a unit's own collision bit on it (0x180: a player's or
// a live monster's plus, a SizeX 3 monster's 3 x 3). The monster's id, or -1.
// Only at skill status 0 (FUN_004d9fc0, View::hand_status: use_hand).
// The facing is FUN_006238c0's (rules::search_facing), the units go in the near rooms' list order
// (FUN_00641cb0, rules::search_enemy_xy_walk: each room's units in the client's own list, unit_filing).
// The pets are monsters there too (near_pets: ours and the party's), their interact bit
// FUN_00465c60's pet arm (pet_interact). It runs with shift, or for the right button with
// no target (rules::search_near).
auto ClientSession::shift_pick(int skill) const -> int {
        const auto* info = scene ? scene->skills.get(skill) : nullptr;
        if (!info || !info->search_enemy_xy) return -1;
        const auto subtile = [](d2d::game::Fine fine) { return int(fine.raw >> 16); };
        const auto cell_subtile = [](float cells) { return int(std::floor(cells * 5)); };
        const int level_id = level ? level->id : 0;
        const auto* left_skill = scene->skills.get(skillbar.left);
        const auto* right_skill = scene->skills.get(skillbar.right);
        const bool target_pet = (left_skill && left_skill->target_pet) || (right_skill && right_skill->target_pet);
        const auto pets = d2d::client::near_pets(view);
        std::vector<d2d::rules::SearchUnit> units;
        std::vector<d2d::rules::RoomUnit> listed;
        units.reserve(view.monsters.size() + pets.size());
        listed.reserve(units.capacity());
        for (const auto& monster : view.monsters) {
            const bool known = monster.type >= 0 && std::size_t(monster.type) < scene->monsters.types.size();
            const bool shift_sel = known && scene->monsters.types[std::size_t(monster.type)].shift_sel;
            units.push_back({ subtile(monster.unit.x), subtile(monster.unit.y), monster.unit.shape.size, 1, monster.alive() ? 1 : 0, monster.targetable(), shift_sel,
                              !monster.ally_not_interact(*scene, level_id) });
            listed.push_back({ level ? d2d::game::room_of(*level, monster.unit.x, monster.unit.y) : -1, true, unit_filing.of(1, std::uint32_t(monster.id)) });
        }
        const bool town = d2d::rules::level_ids::is_town(level_id);
        for (const auto& pet : pets) {
            const bool known = pet.type >= 0 && std::size_t(pet.type) < scene->monsters.types.size();
            const bool shift_sel = known && scene->monsters.types[std::size_t(pet.type)].shift_sel;
            units.push_back({ subtile(pet.unit->x), subtile(pet.unit->y), pet.unit->shape.size, 1, pet.alive ? 1 : 0, pet.alive, shift_sel,
                              d2d::client::pet_interact(town, pet.own, d2d::client::player_hostile(view, pet.owner), target_pet) });
            listed.push_back({ level ? d2d::game::room_of(*level, pet.unit->x, pet.unit->y) : -1, true, unit_filing.of(1, std::uint32_t(pet.id)) });
        }
        // FUN_00641cb0 walks the near list of the player's room, each room's units by their place in its list.
        std::vector<int> rooms;
        if (level)
            for (const auto& [room_level, room] : d2d::game::near_rooms(*scene, *level, view.player.x, view.player.y))
                if (room_level == level) rooms.push_back(room);
        const auto stamped = [&subtile](const UnitState& unit, int spot_x, int spot_y) {
            if (!unit.shape.stamps()) return false;
            const int across = std::abs(spot_x - subtile(unit.x)), down = std::abs(spot_y - subtile(unit.y));
            return unit.shape.box() ? across <= 1 && down <= 1 : across + down <= 1;
        };
        const auto unit_bits = [&](int spot_x, int spot_y) {
            return stamped(view.player, spot_x, spot_y)
                || std::ranges::any_of(view.others, [&](const auto& other) { return !other.ghost && stamped(other.unit, spot_x, spot_y); })
                || std::ranges::any_of(view.monsters, [&](const auto& monster) { return monster.alive() && stamped(monster.unit, spot_x, spot_y); })
                || std::ranges::any_of(pets, [&](const auto& pet) { return pet.alive && stamped(*pet.unit, spot_x, spot_y); });
        };
        // FUN_006238c0: at the path target (+0x10 / +0x12, SP1) use its +0x65;
        // elsewhere use the 64-way direction from the player to that target. The
        // drawn direction repairs +0x65 when the 16-way and 64-way copies differ.
        const auto& self = view.player;
        int facing = self.facing.goal;
        if (d2d::game::missile_direction(self.facing.now, 16) != self.dir) {
            const auto sector = std::ranges::find(d2d::game::kDir16FromSector, self.dir) - std::begin(d2d::game::kDir16FromSector);
            facing = int(sector * 4) & 0x3f;
        }
        facing = d2d::rules::search_facing(subtile(self.x), subtile(self.y),
                                           cell_subtile(view.path_target_x), cell_subtile(view.path_target_y), facing);
        const int pick = d2d::rules::search_enemy_xy_walk(facing, subtile(self.x), subtile(self.y), info->targetable_only, units, listed, rooms, unit_bits);
        if (pick < 0) return -1;
        return std::size_t(pick) < view.monsters.size() ? view.monsters[std::size_t(pick)].id : pets[std::size_t(pick) - view.monsters.size()].id;
    }

// A SearchEnemyNear skill (Raise Skeleton, Corpse Explosion, Iron Golem, Psychic Hammer, Fist of the
// Heavens, Taunt...): game.exe's client takes the unit nearest the click under 10 (FUN_00467880 ->
// FUN_00467490, rules::search_enemy_near; cursor-units.md "The skill's own target search"), from
// the target monster's subtile when there is one: a live monster, or with a TargetCorpse skill a
// corpse in DD; Iron Golem a ground item of a metal base (Items bitfield1 & 2), at any distance.
// None leaves the target and the click as they were. The spot goes to the pick's subtile centre.
// The units go in the near rooms' list order (FUN_0065ac70, rules::search_enemy_near_walk: each
// room's units in the client's own list, unit_filing), so equals tie apart as game.exe's do.
// The other players go in through add_near_players (near_players.cpp: FUN_00465c60's player arm,
// relation bit 8, or FUN_00464f70's TargetAlly party pass), and one picked goes as a type 0 target.
// The ground items go by the order they arrived in their room's list (ground_arrival; only Iron
// Golem's search sees them).
// The pets (near_pets: ours and the party's, and a joined game's monsters with an owner) go
// through FUN_00465c60's pet arm (pet_interact), then FUN_00464ec0's TargetPet pass (ours)
// and FUN_00464f70's TargetAlly pass (an owner in our party; ours while we're in one).
auto ClientSession::near_pick(int skill, int& unit, int& unit_type, float& at_x, float& at_y) const -> bool {
        constexpr int kIronGolemSkill = 0x5a;   // FUN_00467490's FUN_00643ce0 == 0x5a
        const auto* info = scene ? scene->skills.get(skill) : nullptr;
        if (!info || !info->search_enemy_near) return false;
        const auto subtile = [](d2d::game::Fine fine) { return int(fine.raw >> 16); };
        const auto cell_subtile = [](float cells) { return int(std::floor(cells * 5)); };
        const int level_id = level ? level->id : 0;
        const bool iron_golem = skill == kIronGolemSkill;
        const auto* left_skill = scene->skills.get(skillbar.left);
        const auto* right_skill = scene->skills.get(skillbar.right);
        const bool target_ally = (left_skill && left_skill->target_ally)
            || (right_skill && right_skill->target_ally);
        const bool target_pet = (left_skill && left_skill->target_pet)
            || (right_skill && right_skill->target_pet);
        const auto pets = d2d::client::near_pets(view);
        std::vector<d2d::rules::NearUnit> units;
        std::vector<d2d::rules::RoomUnit> listed;
        units.reserve(view.monsters.size() + view.others.size() + (iron_golem ? view.ground.size() : 0) + pets.size());
        listed.reserve(units.capacity());
        const auto same_party = [&](std::uint32_t player_id) {
            if (lan_game()) {                                          // a d2d LAN game: the View's roster
                const auto row = std::ranges::find(view.roster, player_id, &View::RosterRow::id);
                return row != view.roster.end() && view.party >= 0 && row->party == view.party;
            }
            if (!net_game) return true;
            const auto self = net_game->units.find(std::uint64_t(net_game->self_id));
            const auto other = net_game->units.find(std::uint64_t(player_id));
            return self != net_game->units.end() && other != net_game->units.end()
                && self->second.party != 0xffff && self->second.party == other->second.party;
        };
        // We, as FUN_00464f70 sees our own pet's owner: FUN_0047a520(us, us), in a party.
        const auto in_party = [&] {
            if (lan_game()) return view.party >= 0;
            if (!net_game) return true;
            const auto self = net_game->units.find(std::uint64_t(net_game->self_id));
            return self != net_game->units.end() && self->second.party != 0xffff;
        };
        const bool town = d2d::rules::level_ids::is_town(level_id);
        const auto pet_hit = [&](bool own, std::uint32_t owner) {
            return d2d::client::pet_hit(town, own, d2d::client::player_hostile(view, owner), target_pet, target_ally,
                                        own ? in_party() : same_party(owner));
        };
        for (const auto& monster : view.monsters) {
            const bool alive = monster.alive();
            const int mode = alive ? 1 : monster.mode == "DD" ? 0xc : 0;
            const bool known = monster.type >= 0 && std::size_t(monster.type) < scene->monsters.types.size();
            const bool corpse_hit = info->target_corpse && known
                && corpse_cursor_takes(left_skill, right_skill, monster,
                                       scene->monsters.types[std::size_t(monster.type)],
                                       d2d::rules::level_ids::is_town(level_id));
            std::uint32_t owner = 0;
            if (net_game) {
                const auto found = net_game->units.find(std::uint64_t(monster.id));
                if (found != net_game->units.end()) owner = found->second.owner;
            }
            // A joined game's monster with an owner is a pet (FUN_00479150's list).
            const bool interact = owner != 0 ? pet_hit(owner == (net_game ? net_game->self_id : 0), owner)
                                             : !monster.ally_not_interact(*scene, level_id);
            const bool hit = interact && (alive ? monster.targetable() : corpse_hit);
            units.push_back({ 1, subtile(monster.unit.x), subtile(monster.unit.y), mode, false, hit, false });
            listed.push_back({ level ? d2d::game::room_of(*level, monster.unit.x, monster.unit.y) : -1, true, unit_filing.of(1, std::uint32_t(monster.id)) });
        }
        std::vector<std::uint32_t> allied_players;
        if (target_ally)
            for (const auto& other : view.others)
                if (same_party(other.id)) allied_players.push_back(other.id);
        add_near_players(view, level, units, listed, allied_players, &unit_filing);
        if (iron_golem)
            for (std::size_t item = 0; item < view.ground.size(); ++item) {
                const auto& ground = view.ground[item];
                const auto base = scene->rules.item_base.find(ground.item.code);
                const bool metal = base != scene->rules.item_base.end() && (base->second.bitfield1 & 2) != 0;
                units.push_back({ 4, cell_subtile(ground.x), cell_subtile(ground.y), 0, false, true, metal });
                // Its place in its room's list: the order it arrived in, the last first (client::GroundArrival, as the
                // Show Items walk); one not seen yet goes by view order, the newest first.
                const std::uint32_t arrived = ground_arrival.of(ground.id);
                listed.push_back({ level ? d2d::game::room_of(*level, ground.x, ground.y) : -1, true, arrived ? arrived : std::uint32_t(view.ground.size() - item) });
            }
        const std::size_t first_pet = units.size();
        for (const auto& pet : pets) {
            units.push_back({ 1, subtile(pet.unit->x), subtile(pet.unit->y), pet.alive ? 1 : 0, false, pet.alive && pet_hit(pet.own, pet.owner), false });
            listed.push_back({ level ? d2d::game::room_of(*level, pet.unit->x, pet.unit->y) : -1, true, unit_filing.of(1, std::uint32_t(pet.id)) });
        }
        // FUN_0065ac70 walks the near list of the local player's room.
        std::vector<int> rooms;
        if (level)
            for (const auto& [room_level, room] : d2d::game::near_rooms(*scene, *level, view.player.x, view.player.y))
                if (room_level == level) rooms.push_back(room);
        int spot_x = cell_subtile(at_x), spot_y = cell_subtile(at_y);
        const int pick = d2d::rules::search_enemy_near_walk(info->target_corpse, iron_golem, d2d::rules::level_ids::is_town(level_id), -1, view.monster(unit),
                                                            spot_x, spot_y, units, listed, rooms);
        if (pick < 0) return true;
        const auto& found = units[std::size_t(pick)];
        if (std::size_t(pick) < view.monsters.size()) {
            unit = view.monsters[std::size_t(pick)].id;
            unit_type = 1;
        } else if (std::size_t(pick) < view.monsters.size() + view.others.size()) {
            unit = int(view.others[std::size_t(pick) - view.monsters.size()].id);
            unit_type = 0;
        } else if (std::size_t(pick) < first_pet) {                   // Iron Golem's item: the target, type 4
            unit = view.ground[std::size_t(pick) - view.monsters.size() - view.others.size()].id;
            unit_type = 4;
        } else {
            const auto& pet = pets[std::size_t(pick) - first_pet];
            // Our merc in a joined game: the host's id for it (net_overlay keeps it out of net_monsters).
            const bool host_merc = net_game && net_game->merc_id != 0 && view.merc && pet.unit == &view.merc->unit;
            unit = host_merc ? int(net_game->merc_id) : pet.id;
            unit_type = 1;
        }
        at_x = (float(found.x) + 0.5f) / 5;
        at_y = (float(found.y) + 0.5f) / 5;
        return true;
    }

// A SearchOpenXY skill (Fire Wall, Meteor, Blizzard, Eruption, Volcano) cast at a wall: game.exe's
// client moves it to the nearest subtile without bit 1 within 7 and drops the target for the
// ground (FUN_00467880 -> FUN_004677b0, game::search_open_xy; cursor-units.md "The skill's own
// target search"). From the target monster's subtile, else the click's. The spot's centre, or none.
// A dead target becoming the ground first (FUN_00467880, FUN_00466de0) can't happen here: the
// client only passes a live monster (hover, or a held frame's latched one while it lives).
auto ClientSession::open_spot(int skill, int unit, float click_x, float click_y) const -> std::optional<std::pair<float, float>> {
        const auto* info = scene ? scene->skills.get(skill) : nullptr;
        if (!info || !info->search_open_xy || !level) return std::nullopt;
        int spot_x = int(std::floor(click_x * 5)), spot_y = int(std::floor(click_y * 5));
        if (const int target = view.monster(unit); target >= 0) {
            const auto& monster = view.monsters[std::size_t(target)].unit;
            spot_x = int(monster.x.raw >> 16);
            spot_y = int(monster.y.raw >> 16);
        }
        const auto flags = [&](int at_x, int at_y) { return level->blocked((float(at_x) + 0.5f) / 5, (float(at_y) + 0.5f) / 5, 1) ? 1 : 0; };
        const auto spot = d2d::game::search_open_xy(spot_x, spot_y, flags);
        if (!spot) return std::nullopt;
        return std::pair{ (float(spot->first) + 0.5f) / 5, (float(spot->second) + 0.5f) / 5 };
    }

// Whether the mouse's move goes out, as game.exe's client lets it
// (collision.md "What a held frame sends"). On a warp: a held frame does
// nothing while the player walks (FUN_00462930), and a click goes once
// each 500 ms (FUN_00461dc0's type 5), a held one after a stop as a fresh
// click. On the ground a held frame of a walking player goes each 7 ticks
// (FUN_004623c0). The World tells a warp's click by its spot, so this does.
auto ClientSession::click_goes(cmd::Move& move, std::uint32_t frame_ms) -> bool {
        const int mode = view.player.walking ? 2 : 1;
        if (level && std::ranges::any_of(level->warps, [&](const auto& warp) { return d2d::game::World::warp_clicked(warp, move.x, move.y); })) {
            if (!move.fresh && !d2d::rules::held_frame_goes(d2d::rules::kUnitWarp, mode)) return false;
            if (!d2d::rules::warp_click_goes(frame_ms, warp_click_until)) return false;
            warp_click_until = frame_ms + d2d::rules::kWarpClickWaitMs;
            move.fresh = true;
            return true;
        }
        const std::uint32_t tick = frame_ms / d2d::game::kTickMs;
        if (!d2d::rules::held_walk_goes(move.fresh ? d2d::rules::kClickPress : d2d::rules::kClickHeld, mode, tick, held_walk_tick)) return false;
        held_walk_tick = tick;
        return true;
    }

/**
 * Report whether gameplay input owns the field. Open panels, assignment editors, held items,
 * dialogs and chat prevent field actions from leaking through UI interaction.
 */
auto ClientSession::pad_field() const -> bool {
        return have_world && !inv_open && !char_open && !tree_open && !stash_open && !cube_open && !belt_open && !belt_up.shown && !quest_log.open && !hireling.open && !help.open && !party.open
            && !game_menu.open && !controls.open && !waypoint.open && npc_menu.npc < 0 && speech.npc < 0 && store.npc < 0 && !held && identify_with < 0
            && !skillbar.picking && skill_strip < 0 && touch_assign == skillpad::kUnset && touch_bind == TouchBindPhase::Off && !chat_typing && !gold_box
            && !(net_game && net_game->trade.state != 0);
    }

auto ClientSession::mini_right() const -> bool {
        if (inv_open || tree_open) return true;
        if (!scene) return false;
        const int boxes = scene->belts[std::size_t(belt_index(*scene, character.items))].boxes;
        return belt_popup::moves_mini_panel(belt_up, belt_open, boxes);
    }

// What the pad's A would act on now: a monster in reach in the facing (the
// held target first), else, with `uses` (a fresh press), the ground item,
// then the NPC, object, town portal or corpse in reach there.
auto ClientSession::pad_aim(int skill, bool steering) const -> pad::Aim {
        const auto* info = scene ? scene->skills.get(skill) : nullptr;
        // Skills.txt's range is none / h2h / range / both; spells (Fire Ball: none) fire a missile.
        const bool ranged = info && (!info->srvmissile.empty() || info->range == "range");
        if (!ranged) return {};
        return { 12.f, 14.f, steering ? pad::Aim{}.cone_cos : -2.f };   // the stick left alone: any way round
    }

auto ClientSession::pad_pick(const PadPlayer& player_pad, const UnitState& unit, bool uses, const pad::Aim& aim, bool monsters) const -> PadPick {
        const float hero_x = unit.x, hero_y = unit.y, face_x = player_pad.face_x, face_y = player_pad.face_y;
        if (monsters) {
            std::vector<pad::Candidate> foes;
            for (const auto& monster : view.monsters)
                if (monster.alive() && !monster.ally_not_interact(*scene, level ? level->id : 0)) foes.push_back({ monster.id, monster.unit.x, monster.unit.y });   // not a converted one, as the cursor
            if (const int hit = pad::pick_target(hero_x, hero_y, face_x, face_y, foes, player_pad.target, aim); hit >= 0)
                return { PadPick::kMonster, foes[std::size_t(hit)].id, foes[std::size_t(hit)].x, foes[std::size_t(hit)].y };
            // Out of town, a foe close on any side beats the facing: A swung at the air while a Brute hit from behind
            // (55 to 17 HP, six presses) and while a Fallen stood on the hero (the emulator play test). The prompt names it too.
            if (!(level && d2d::rules::level_ids::is_town(level->id)))
                if (const int hit = pad::pick_target(hero_x, hero_y, 0.f, 0.f, foes, -1, pad::Aim{ 2.5f, 2.5f, -2.f }); hit >= 0)
                    return { PadPick::kMonster, foes[std::size_t(hit)].id, foes[std::size_t(hit)].x, foes[std::size_t(hit)].y };
        }
        if (!uses) return {};
        // A handheld: only what stands inside the top screen's view (its feet well in, as the art rises from them).
        // By distance alone the prompt named a chest, a bed, the waypoint and the Den's mouth off or at the screen's
        // edge (the emulator play test): the view is wider than tall, and more of it lies above the hero than below.
        const float zoom = float(g_clip_bottom - g_clip_top) / float(kHandheldHeight);
        const auto in_view = [&](float x, float y) {
            if (!g_world_only) return true;
            const float across = (x - hero_x - (y - hero_y)) * float(kIsoW / 2), down = (x - hero_x + (y - hero_y)) * float(kIsoH / 2);
            return std::abs(across) <= 176.f * zoom && down >= -96.f * zoom && down <= 92.f * zoom;
        };
        std::vector<pad::Candidate> drops;
        for (const auto& item : view.ground) if (in_view(item.x, item.y)) drops.push_back({ item.id, item.x, item.y });
        if (const int pick = pad::pick_target(hero_x, hero_y, face_x, face_y, drops, -1, pad::Aim{ 3.5f, 3.5f, -0.2f }); pick >= 0)
            return { PadPick::kItem, drops[std::size_t(pick)].id, drops[std::size_t(pick)].x, drops[std::size_t(pick)].y };
        // Right by the hero on any side: a Chipped Ruby's label just above the hero got no prompt, the hero facing away (round 19).
        if (const int pick = pad::pick_target(hero_x, hero_y, 0.f, 0.f, drops, -1, pad::Aim{ 1.6f, 1.6f, -2.f }); pick >= 0)
            return { PadPick::kItem, drops[std::size_t(pick)].id, drops[std::size_t(pick)].x, drops[std::size_t(pick)].y };
        // The player's corpse first: it lies where they rise, by Warriv, and "Talk to Warriv" hid its prompt (round 18).
        std::vector<pad::Candidate> bodies;
        for (const auto& corpse : view.corpses) if (in_view(corpse.x, corpse.y)) bodies.push_back({ -3000 - corpse.which, corpse.x, corpse.y });
        if (const int pick = pad::pick_target(hero_x, hero_y, face_x, face_y, bodies, -1, pad::Aim{ 3.5f, 3.5f, -2.f }); pick >= 0)
            return { PadPick::kThing, bodies[std::size_t(pick)].id, bodies[std::size_t(pick)].x, bodies[std::size_t(pick)].y };
        std::vector<pad::Candidate> things;      // NPCs and objects you can use
        if (level)
            for (std::size_t i = 0; i < level->npcs.size(); ++i) {
                const auto& npc = level->npcs[i];
                const UnitState* state = i < view.npc_states.size() ? &view.npc_states[i] : nullptr;
                if ((state && state->hidden) || npc.name.empty()) continue;
                const std::string_view object_mode = state && !state->mode.empty() ? std::string_view(state->mode) : std::string_view(npc.mode);
                if (npc.root == "objects" ? !(npc.selectable >> game::mode_index(object_mode) & 1) : object_mode == "DT" || object_mode == "DD") continue;
                if (!in_view(state ? state->x : npc.x, state ? state->y : npc.y)) continue;
                things.push_back({ int(i), state ? state->x : npc.x, state ? state->y : npc.y });
            }
        for (const auto& portal : view.portals)  // Interact's ids, as the mouse's hover names them (Cain's, 8, has no name)
            if (portal.which < int(d2d::game::World::kGamePortals) && in_view(portal.x, portal.y)) things.push_back({ -2000 - portal.which, portal.x, portal.y });
        for (const auto& corpse : view.corpses) things.push_back({ -3000 - corpse.which, corpse.x, corpse.y });
        // A cave mouth or stairs: the mouse clicks its Select box (World::warp_clicked), the pad aims at its tile unit.
        // One with no box goes through the object by it (a trapdoor, the temple stairs), already a thing above.
        constexpr int kWarpIds = -5000;
        if (level)
            for (std::size_t i = 0; i < level->warps.size(); ++i)
                if (d2d::game::World::warp_has_click_box(level->warps[i]) && in_view(level->warps[i].unit_x, level->warps[i].unit_y))
                    things.push_back({ kWarpIds - int(i), level->warps[i].unit_x, level->warps[i].unit_y });
        // 3.5, not 4.5: at 4.5 the prompt named a well and Akara at or past the top screen's edge (the emulator play test).
        const int pick = pad::pick_target(hero_x, hero_y, face_x, face_y, things, -1, pad::Aim{ 3.5f, 3.5f, -0.2f });
        if (pick < 0) return {};
        const auto& thing = things[std::size_t(pick)];
        if (thing.id <= kWarpIds) {
            const int warp = kWarpIds - thing.id;
            const auto [click_x, click_y] = d2d::game::World::warp_click_spot(level->warps[std::size_t(warp)]);
            return { PadPick::kWarp, warp, click_x, click_y };
        }
        return { PadPick::kThing, thing.id, thing.x, thing.y };
    }

auto ClientSession::pad_walk(PadPlayer& player_pad, const UnitState& unit, bool dead, bool field, const Send& out) -> void {
        if (&player_pad == &pad && drive_map_walk(unit, dead, field, out)) return;   // a name tapped on the map, walked to
        const bool walk = field && player_pad.move.active && !dead;
        if (walk) {
            auto step = pad::world_step(player_pad.move.x, player_pad.move.y, kIsoW, kIsoH, 6.f);
            // Stuck against something: turn the walk till it goes again (PadPlayer::slide).
            bool fresh = false;
            const std::uint32_t now = std::uint32_t(SDL_GetTicks());
            const float length = std::hypot(step.x, step.y);
            const float dir_x = length > 0 ? step.x / length : 0, dir_y = length > 0 ? step.y / length : 0;
            // A handheld: look ahead on the walk grid. The way the stick points blocked within a cell, the nearest free way
            // (45 degrees, then 90) on the side last taken: the hero follows a fence or a cave wall instead of stopping at
            // it (the stuck turns below went back to the stick's way after a second and hit the wall again: rounds 13, 15).
            int steer = 0;
            if (g_world_only && level && length > 0) {
                // Just ahead only: looking a whole cell on saw a post past a gate's opening and turned the walk away from
                // the way through (the camp's south exit held a tester's hero: the scripted runs, round 10).
                const auto clear = [&](float x, float y) { return !level->blocked(unit.x + x * 0.4f, unit.y + y * 0.4f); };
                if (!clear(dir_x, dir_y)) {
                    const int side = player_pad.steer_side != 0 ? player_pad.steer_side : 1;
                    for (const int turn : { side, -side, 2 * side, -2 * side, 3 * side, -3 * side }) {   // 135: out of a notch between posts
                        const float angle = float(turn) * 0.785398f, c = std::cos(angle), sn = std::sin(angle);
                        const float x = dir_x * c - dir_y * sn, y = dir_x * sn + dir_y * c;
                        if (!clear(x, y)) continue;
                        steer = turn;
                        player_pad.steer_side = turn > 0 ? 1 : -1;
                        step = pad::WorldStep{ x * length, y * length };
                        break;
                    }
                } else player_pad.steer_side = 0;
            }
            if (steer != player_pad.steer) { fresh = true; player_pad.steer = steer; }
            if (steer != 0) { player_pad.slide = 0; player_pad.progress_x = unit.x; player_pad.progress_y = unit.y; player_pad.progress_at = now; }   // steering: the stuck turns wait
            else if (!player_pad.walking || dir_x * player_pad.slide_dir_x + dir_y * player_pad.slide_dir_y < 0.9f) {
                player_pad.slide = 0; player_pad.slide_dir_x = dir_x; player_pad.slide_dir_y = dir_y;
                player_pad.progress_x = unit.x; player_pad.progress_y = unit.y; player_pad.progress_at = now;
            } else if (now - player_pad.progress_at >= 350) {
                const bool moved = std::hypot(unit.x - player_pad.progress_x, unit.y - player_pad.progress_y) >= 0.4f;
                if (!moved) {
                    static constexpr int kTurns[] = { 0, 1, -1, 2, -2, 3, -3 };
                    int at = 0;
                    while (at < 7 && kTurns[at] != player_pad.slide) ++at;
                    player_pad.slide = kTurns[(at + 1) % 7];
                    d2d::log::info("pad walk: stuck at {:.1f}, {:.1f}; turning {} degrees", unit.x, unit.y, player_pad.slide * 45);
                    fresh = true;                             // the turned walk goes out fresh
                    player_pad.slide_good = 0;
                } else if (player_pad.slide != 0 && ++player_pad.slide_good >= 3) { player_pad.slide = 0; fresh = true; }   // past it: the stick's own way again
                player_pad.progress_x = unit.x; player_pad.progress_y = unit.y; player_pad.progress_at = now;
            }
            if (player_pad.slide != 0) {
                const float turn = float(player_pad.slide) * 0.785398f, c = std::cos(turn), s = std::sin(turn);
                step = pad::WorldStep{ step.x * c - step.y * s, step.x * s + step.y * c };
            }
            // Walk or run is the run toggle's (R, the left stick's click), as with the mouse. A handheld has no
            // stick to click: its circle pad pushed most of the way runs, less walks.
            if (g_world_only && player_pad.move.tilt > 0) {
                const int run = player_pad.move.tilt >= 0.7f ? 1 : 0;
                if (run != player_pad.run_sent) { out(cmd::Run{ run == 1 }); player_pad.run_sent = run; }
            }
            out(cmd::Move{ unit.x + step.x, unit.y + step.y, !player_pad.walking || fresh });
        } else if (player_pad.walking) {
            out(cmd::Move{ unit.x, unit.y, true });   // stick centred: stop here, not at the old destination
        }
        player_pad.walking = walk;
    }

auto ClientSession::coop_seat(int seat, int colour, const pad::Sample& pad_now) -> void {
        if (!scene || std::ranges::contains(coop, seat, &CoopPlayer::seat)) return;
        std::vector<std::string> playing;
        for (const auto& in_game : world.players) playing.push_back(in_game->character.name);
        auto& waiting = coop.emplace_back();
        waiting.mapper = pad::Mapper{ pad_config };
        (void)waiting.mapper.step(pad_now, pad::Context::Menu, 0);
        waiting.seat = seat;
        waiting.colour = colour;
        waiting.roster = open_roster(*scene, playing, world.lead().character.header);
    }

auto ClientSession::lead_leaves() -> int {
        // World::leave makes slot [1] the lead: the seat of whoever plays it, so their own pad keeps them.
        if (world.players.size() < 2) return -1;
        const auto next = std::ranges::find(coop, world.players[1]->id, &CoopPlayer::id);
        if (next == coop.end()) return -1;
        take_focus(hero.id);
        hand_items.erase(hero.id);
        if (scene && level) save_automap(automap, automap_dir(world), character.name, scene->map_seed, level->layer);
        if (const auto why = world.leave(hero.id); !why.empty()) d2d::log::warn("{}", why);
        // The next player's character is the screen's now (`hero` is slot [0], theirs).
        static_cast<Character&>(character) = hero.character;
        character.hardcore = hero.character.header.hardcore();
        character.selected = kSaveClassToUi[std::clamp(int(hero.character.header.cls), 0, 6)];
        skillbar.left = int(hero.character.header.left_skill); skillbar.right = int(hero.character.header.right_skill);
        load_hands(hero.id);
        skillbar_set = int(hero.character.header.weapon_set);
        const int seat = next->seat;
        lead_colour = next->colour;
        pad = next->pad;
        coop.erase(next);
        view_enc.reset();                             // the next View whole: another player's
        slide_from.clear();                          // a new View, not the next tick: nothing slides into it
        publish();
        return seat;
    }

// The level's objects' sounds as the client plays them (FUN_004cb460's object
// branch): the row a mode plays as an object enters it (none as it first
// shows), and its looping row while it's in that mode in sight (the 14 cells
// view_units draws: the unit is there), started again when it ends.
auto ClientSession::object_sounds(const Audio& audio, std::uint32_t frame_ms, float sight_x, float sight_y) -> void {
        object_loops.clear();
        if (!level || !scene) return;
        if (object_level != level) { object_modes.assign(level->npcs.size(), {}); object_called.assign(level->npcs.size(), 0); object_level = level; }   // a new level: nothing has changed yet
        if (object_modes.size() != level->npcs.size()) { object_modes.resize(level->npcs.size()); object_called.resize(level->npcs.size()); }
        for (std::size_t i = 0; i < level->npcs.size() && i < view.npc_states.size(); ++i) {
            const auto& npc = level->npcs[i];
            const auto& state = view.npc_states[i];
            auto& was = object_modes[i];
            if (npc.root != "objects" || state.hidden || std::abs(state.x - sight_x) >= 14 || std::abs(state.y - sight_y) >= 14) { was = {}; continue; }
            const std::string_view mode = state.mode.empty() ? std::string_view("NU") : std::string_view(state.mode);
            const auto object_unit = d2d::game::unit_key(d2d::game::kSoundOnObject, int(i));
            if (!was.empty() && was != mode)
                cues.cue_on(object_unit, d2d::rules::object_sound(npc.object_id, d2d::game::mode_index(mode), d2d::game::mode_index(was)), frame_ms, state.x, state.y);
            was = mode;
            const auto subtile = [](float value) { return int(std::floor(value * 5)); };
            const int range = d2d::rules::unit_range(subtile(state.x) - subtile(sight_x), subtile(state.y) - subtile(sight_y), npc.size_x, 2);
            if (const int call = d2d::rules::object_call(npc.object_id, d2d::game::mode_index(mode), range, object_called[i] != 0); call > 0) {
                cues.cue_on(object_unit, call, frame_ms, state.x, state.y);
                object_called[i] = 1;
            }
            if (const int loop = d2d::rules::object_loop(npc.object_id, d2d::game::mode_index(mode)); loop > 0) {
                const int owner = -1 - int(i);
                object_loops.push_back(owner);
                if (!audio.owner_playing(owner) && !std::ranges::contains(cues.due, owner, &d2d::game::Cues::Cue::owner)) cues.cue_on(object_unit, loop, frame_ms, state.x, state.y, owner);
            }
        }
        // The river's sound objects, client units of their own (river_up), in NU from the start: their loop alone.
        constexpr int kRiverOwners = 0x100000;                   // owners and sound units past any level's objects
        const int river_loop = d2d::rules::object_loop(d2d::rules::object_ids::kRiverSound, d2d::game::mode_index("NU"));
        for (std::size_t i = 0; river_loop > 0 && i < river_sounds.size(); ++i) {
            const auto& river = river_sounds[i];
            if (std::abs(river.x - sight_x) >= 14 || std::abs(river.y - sight_y) >= 14) continue;
            const int owner = -1 - kRiverOwners - int(i);
            object_loops.push_back(owner);
            if (!audio.owner_playing(owner) && !std::ranges::contains(cues.due, owner, &d2d::game::Cues::Cue::owner))
                cues.cue_on(d2d::game::unit_key(d2d::game::kSoundOnObject, kRiverOwners + int(i)), river_loop, frame_ms, river.x, river.y, owner);
        }
    }

auto ClientSession::set_pad_config(const pad::Config& config) -> void {
        pad.teleport.clear();
        pad_config = config;
        lead_mapper = pad::Mapper{ config };
        for (auto& coop_player : coop) coop_player.mapper = pad::Mapper{ config };
    }

auto ClientSession::coop_join(int seat, const Character& joining) -> void {
        auto found = std::ranges::find(coop, seat, &CoopPlayer::seat);
        if (found == coop.end()) { coop.emplace_back().seat = seat; found = coop.end() - 1; found->mapper = pad::Mapper{ pad_config }; }
        found->id = world.join(joining).id;
        found->roster.reset();
        load_skill_sheet(joining.name);
    }

auto ClientSession::coop_text(std::string_view text, bool backspace) -> void {
        for (auto& coop_player : coop)
            if (coop_player.roster && roster_typing(*coop_player.roster)) { roster_text(*coop_player.roster, text, backspace); return; }
    }

auto ClientSession::coop_typing() const -> bool {
        return std::ranges::any_of(coop, [](const CoopPlayer& coop_player) { return coop_player.roster && roster_typing(*coop_player.roster); });
    }

auto ClientSession::coop_enter() -> void {
        if (!scene) return;
        for (auto& coop_player : coop)
            if (coop_player.roster && roster_typing(*coop_player.roster)) {
                if (const auto choice = roster_input(*coop_player.roster, pad::Actions{ .keys = { pad::Key::Return } }, *scene)) (void)coop_choose(coop_player.seat, *choice);
                return;
            }
    }

auto ClientSession::coop_leave(int seat) -> void {
        const auto found = std::ranges::find(coop, seat, &CoopPlayer::seat);
        if (found == coop.end()) return;
        if (found->id == focus_id()) take_focus(hero.id);   // their screen goes back first
        if (found->id > 0)                              // still choosing: no one in the game to leave
            if (const auto why = world.leave(found->id); !why.empty()) d2d::log::warn("co-op seat {}: {}", seat, why);
        coop.erase(found);
    }

auto ClientSession::coop_pad(int seat, const pad::Sample& sample, float seconds) -> void {
        const auto found = std::ranges::find(coop, seat, &CoopPlayer::seat);
        if (found == coop.end()) return;
        auto& coop_player = *found;
        if (coop_player.roster) {                       // still choosing: the pad plays the roster
            const auto actions = coop_player.mapper.step(sample, pad::Context::Menu, seconds);
            if (const auto choice = scene ? roster_input(*coop_player.roster, actions, *scene) : std::nullopt) (void)coop_choose(seat, *choice);
            return;
        }
        const auto in_world = std::ranges::find(world.players, coop_player.id, [](const auto& each) { return each->id; });
        if (in_world == world.players.end() || coop_player.id == focus_id()) return;   // the screen's: main's pad pipeline plays it
        const auto opens = field_play(coop_player.pad, coop_player.mapper, **in_world, sample, seconds,
                                      [&](const Command& command) { coop_player.orders.push_back(command); });
        // This pad's own flag. Another seat's field_play cannot clear it.
        if (std::exchange(coop_player.pad.wants_strip, false) && focus_free()) { take_focus(coop_player.id); skill_strip = 0; return; }
        // A panel, the game menu or the skill picker: the screen is theirs, when no one else has it.
        if (opens.empty() || !focus_free()) return;
        take_focus(coop_player.id);
        for (const pad::Key key : opens)                // the keys that opened it, for this frame's UI
            if (key == pad::Key::Up) pad_open_picker(); // field_play's stand-in for the picker
            else focus_keys.push_back(pad_keycode(key));
    }

// A seat's roster choice made (in the game or the lobby): a save joins, a
// new character is made and saved at once (as char-create's OK). False
// for a name a player in the game or a save on disk has (char-create's).
auto ClientSession::coop_choose(int seat, const RosterChoice& choice) -> bool {
        if (!scene) return false;
        const auto& lead = world.lead().character.header;
        if (choice.save >= 0) {
            coop_join(seat, character_of_save(*scene, std::size_t(choice.save)));
            return true;
        }
        const auto lower = [](char letter) { return std::tolower(static_cast<unsigned char>(letter)); };
        const auto same = [&](const std::string& name) { return std::ranges::equal(name, choice.name, {}, lower, lower); };
        if (std::ranges::any_of(world.players, [&](const auto& each) { return same(each->character.name); })
            || (world.characters && std::filesystem::exists(world.characters->path(choice.name)))) return false;
        coop_join(seat, made_character(*scene, choice.cls, choice.name, lead.hardcore(), lead.expansion(), rng));
        auto& made = *world.players.back();
        world.each_player([&](World::Player& each) {
            if (&each != &made) return;
            if (const auto why = world.save(); !why.empty()) d2d::log::warn("{}: {}", made.character.name, why);
        });
        return true;
    }

auto ClientSession::lead_pad(const pad::Sample& sample, float seconds) -> void {
        (void)field_play(lead_field, lead_mapper, hero, sample, seconds, [&](const Command& command) { lead_orders.push_back(command); });
        lead_field.wants_strip = false;            // the lead's Start does not take the screen back
    }

/**
 * Resolve controller movement and field action commands for the selected player. A fresh press
 * permits interaction/pickup; held combat does not acquire loot after a kill.
 */
auto ClientSession::field_play(PadPlayer& player_pad, pad::Mapper& mapper, const World::Player& hero_there, const pad::Sample& sample, float seconds,
                      const Send& out) -> std::vector<pad::Key> {
        const auto actions = mapper.step(sample, pad::Context::Game, seconds);
        player_pad.move = { actions.move_x, actions.move_y, actions.move_active, actions.click_press, actions.click_down, actions.rclick_press,
                            actions.aim_active, actions.aim_x, actions.aim_y };
        std::vector<pad::Key> opens;
        for (const pad::Key key : actions.keys)
            switch (key) {
                case pad::Key::ToggleRun:   out(cmd::Run{ !hero_there.running }); break;
                case pad::Key::Belt1:       if (&player_pad == &pad) note_belt(0); out(cmd::UseBelt{ 0 }); break;
                case pad::Key::Belt2:       if (&player_pad == &pad) note_belt(1); out(cmd::UseBelt{ 1 }); break;
                case pad::Key::Belt3:       if (&player_pad == &pad) note_belt(2); out(cmd::UseBelt{ 2 }); break;
                case pad::Key::Belt4:       if (&player_pad == &pad) note_belt(3); out(cmd::UseBelt{ 3 }); break;
                case pad::Key::SwapWeapons: out(cmd::SwapWeapons{}); break;
                case pad::Key::Inventory: case pad::Key::Character: case pad::Key::SkillTree: case pad::Key::QuestLog:
                case pad::Key::Automap: case pad::Key::Escape:
                    opens.push_back(key); break;
                default: break;
            }
        if (actions.skill_picker) opens.push_back(pad::Key::Up);          // the wheel
        player_pad.wants_strip = actions.panel_strip;
        const bool dead = hero_there.pmode == game::kModeDT || hero_there.pmode == game::kModeDD;
        const bool field = !game_menu.open;
        pad_walk(player_pad, hero_there.player, dead && !hero_there.ghost, field, out);   // a ghost walks
        apply_skill_pad(player_pad, hero_there.player, dead, field, hero_there.character.name, int(hero_there.character.header.right_skill),
                        hero_there.character.header.expansion(), actions, out);
        static constexpr std::array<pad::Key, 5> kPanelKeys = {
            pad::Key::Character, pad::Key::Inventory, pad::Key::SkillTree, pad::Key::Automap, pad::Key::QuestLog };
        const int panel = std::exchange(player_pad.wants_panel, -1);
        if (panel >= 0 && panel < int(kPanelKeys.size())) opens.push_back(kPanelKeys[std::size_t(panel)]);
        return opens;
    }

auto ClientSession::focus_id() const -> int { return focus > 0 ? focus : hero.id; }

auto ClientSession::body_near(float x, float y, float reach) const -> const View::Body* {
        const View::Body* best = nullptr;
        for (const auto& body : view.bodies)
            if (const float apart = std::hypot(body.x - x, body.y - y); apart <= reach && (!best || apart < std::hypot(best->x - x, best->y - y))) best = &body;
        return best;
    }

auto ClientSession::focused() -> World::Player& {
        const auto found = std::ranges::find(world.players, focus_id(), [](const auto& each) { return each->id; });
        return found == world.players.end() ? hero : **found;
    }

auto ClientSession::focus_free() const -> bool { return focus_id() == hero.id && pad_field() && !game_menu.open && !automap.open; }

auto ClientSession::focus_seat() const -> int {
        const auto found = std::ranges::find(coop, focus_id(), &CoopPlayer::id);
        return found == coop.end() ? 0 : found->seat;
    }

auto ClientSession::focus_colour() const -> int {
        const auto found = std::ranges::find(coop, focus_id(), &CoopPlayer::id);
        return found == coop.end() ? lead_colour : found->colour;
    }

auto ClientSession::load_hands(int id) -> void {
        const auto kept = hand_items.contains(id) ? hand_items.at(id) : HandItems{};
        skillbar.left_item = kept.left; skillbar.right_item = kept.right; skillbar.hotkey_items = kept.hotkeys;
    }

auto ClientSession::take_focus(int id) -> void {
        if (id == focus_id()) return;
        hand_items[focus_id()] = { skillbar.left_item, skillbar.right_item, skillbar.hotkey_items };   // the last owner's charged entries, kept
        // Whatever the last owner had open shuts (it's theirs, not the next one's).
        inv_open = char_open = stash_open = cube_open = tree_open = belt_open = false;
        report_storage_closes();                      // as the last owner's
        quest_log.open = false; automap.open = false; skillbar.picking = 0;
        npc_menu = {}; speech = {}; waypoint = {}; store = {}; use_item = {}; menu_after_speech = -1;
        focus = id == hero.id ? 0 : id;
        auto& owner = focused();
        static_cast<Character&>(character) = owner.character;
        character.hardcore = owner.character.header.hardcore();
        character.selected = kSaveClassToUi[std::clamp(int(owner.character.header.cls), 0, 6)];
        skillbar.left = int(owner.character.header.left_skill); skillbar.right = int(owner.character.header.right_skill);
        load_hands(id);
        skillbar_set = int(owner.character.header.weapon_set);
        quest_log.sent_known = false;
        pad = {};
        view_enc.reset();                             // the next View whole: another player's
        slide_from.clear();                          // a new View, not the next tick: nothing slides into it
        publish();
        d2d::log::info("co-op: the screen is {}'s", owner.character.name);
    }

// The queue on `net` takes whoever has the screen when the tick drains it, which may have
// changed by then. A LAN client's go through `net` to the host (one player, its own).
auto ClientSession::order_as(int player_id, Command command) -> void {
        if (lan_client) net.send(command);
        else if (player_id == hero.id) lead_orders.push_back(std::move(command));
        else if (const auto seat = std::ranges::find(coop, player_id, &CoopPlayer::id); seat != coop.end())
            seat->orders.push_back(std::move(command));
        // a partner gone: World dropped their orders as they left
    }

// Shut, by its button or any other way, the World hears it (C->S 0x4f 0x12 / 0x17), sampled
// once a frame after all of the last frame's panel changes, so an open and an Escape on the
// next frame still make a close; and again just before the stash or the Cube opens, so a close
// and a reopen in one frame (the Quest Log's key, then a right-click on the Cube) still make
// one. A joined game's Cube close goes to its host (net.cpp); its stash close isn't sent there.
auto ClientSession::report_storage_closes() -> void {
        const bool report = have_world && !net_game;
        if (std::exchange(stash_was_open, stash_open) && !stash_open && report) order_as(focus_id(), cmd::CloseStorage{ false });
        if (std::exchange(cube_was_open, cube_open) && !cube_open && report) order_as(focus_id(), cmd::CloseStorage{ true });
    }

/**
 * Return the current panel control for controller focus, or no focus for a self-highlighting
 * radial. Prefer a skill icon when entering the skill tree.
 */
auto ClientSession::pad_focus() const -> std::optional<PadFocus> {
        if (controls.open) {                                            // Configure Controls: the selected row's column
            const auto [focus_x, focus_y] = controls.focus();
            return PadFocus{ 9000 + controls.sel * 2 + controls.column + (controls.pad_page ? 1000 : 0), focus_x, focus_y };
        }
        if (skillbar.picking == 3) return std::nullopt;                // the wheel draws its own highlight
        if (skillbar.picking) {                                         // the hand's skill now, else its button
            const bool on_left = skillbar.picking == 1;
            const auto rows = skillbar.rows(on_left);
            for (std::size_t row = 0; row < rows.size(); ++row)
                for (std::size_t col = 0; col < rows[row].size(); ++col)
                    if (rows[row][col] == skillbar.hand(on_left)) {
                        const auto [icon_x, icon_y] = skillbar.picker_at(rows, on_left, int(row), int(col));
                        return PadFocus{ 3000 + skillbar.picking, icon_x + SkillBar::kIcon / 2, icon_y - SkillBar::kIcon / 2 };
                    }
            return PadFocus{ 3000 + skillbar.picking, (on_left ? SkillBar::kButtonLeftX : SkillBar::kButtonRightX) + SkillBar::kIcon / 2, int(kScreenHeight) - SkillBar::kIcon / 2 };
        }
        if (tree_open && scene) {
            for (const auto& node : scene->rules.class_skills[std::size_t(std::max(character.character_class, 0))])
                if (node.page == tree_tab) {
                    const auto [pixel_x, pixel_y] = skill_icon_at(node);
                    if (pixel_x > -1000) return PadFocus{ 7000 + tree_tab, pixel_x + 24, pixel_y - 24 };
                }
        }
        if (game_menu.open) {                                           // its highlight: the d-pad steps it by key, the cursor follows
            const int count = int(game_menu.rows().size());
            return PadFocus{ 1000 + game_menu.menu * 64 + game_menu.sel, int(kScreenWidth) / 2, game_menu.top() + game_menu.step() * game_menu.sel + count + game_menu.step() / 2 };
        }
        if (waypoint.open) return PadFocus{ 4000 + waypoint.tab, kCharPanelX + 17 + 140, 60 + kWpHitTop[0] + 15 };   // the tab's first row
        if (npc_menu.npc >= 0) {
            int base = npc_menu.y;
            for (const auto& line : npc_menu.lines) {                   // the topmost line you can choose
                base += line.height;
                if (!line.header) return PadFocus{ 2000 + npc_menu.npc * 64 + int(npc_menu.lines.size()), npc_menu.x + npc_menu.box_width / 2, base - 4 };
            }
        }
        return std::nullopt;
    }

// Where a panel's d-pad hops the cursor: each item and free cell of the open
// grids, the body slots, and a store's stock (with an item held, the stock
// grid's middle: dropping it there sells it).
/**
 * Collect valid controller cursor destinations for the currently open panel. Skill-tree entries and
 * its close button share the same geometry as drawing and hit testing.
 */
auto ClientSession::pad_snap_points() const -> std::vector<pad::Point> {
        std::vector<pad::Point> points;
        if (!scene) return points;
        const auto centre = [&](int x, int y, int width, int height) { points.push_back({ x + width / 2, y + height / 2 }); };
        const auto& inv = scene->inv_layout[std::size_t(std::max(character.character_class, 0))];
        std::vector<std::pair<const Scene::InvLayout*, int>> grids;
        if (inv_open) grids.emplace_back(&inv, d2d::d2s::item_panel::kInventory);
        if (cube_open) grids.emplace_back(&scene->cube_layout, d2d::d2s::item_panel::kCube);
        else if (stash_open) grids.emplace_back(&scene->stash_layout[character.expansion ? 1 : 0], d2d::d2s::item_panel::kStash);
        for (const auto& [layout, panel] : grids) {
            std::vector<bool> taken(std::size_t(layout->cols * layout->rows));
            for (const auto& item : character.items) {
                if (item.location != d2d::d2s::item_location::kStored || item.panel != panel) continue;
                const auto rect = grid_rect(*scene, *layout, item);
                centre(rect[0], rect[1], rect[2], rect[3]);
                const auto [width, height] = d2d::rules::item_size(scene->rules, item.code);
                for (int row = item.row; row < item.row + height && row < layout->rows; ++row)
                    for (int col = item.column; col < item.column + width && col < layout->cols; ++col) taken[std::size_t(row * layout->cols + col)] = true;
            }
            for (int row = 0; row < layout->rows; ++row)
                for (int col = 0; col < layout->cols; ++col)
                    if (!taken[std::size_t(row * layout->cols + col)])
                        centre(layout->grid_x + col * layout->box_w, layout->grid_y + row * layout->box_h, layout->box_w, layout->box_h);
        }
        if (inv_open)
            for (int slot = d2d::d2s::body_location::kFirst; slot <= d2d::d2s::body_location::kLast; ++slot)
                if (const auto& rect = inv.slots[std::size_t(slot)]; rect[2] > 0) centre(rect[0], rect[1], rect[2], rect[3]);
        if (skillbar.picking) {                                         // the picker's icons and both hands' buttons
            const bool on_left = skillbar.picking == 1;
            const auto rows = skillbar.rows(on_left);
            for (std::size_t row = 0; row < rows.size(); ++row)
                for (std::size_t col = 0; col < rows[row].size(); ++col) {
                    const auto [icon_x, icon_y] = skillbar.picker_at(rows, on_left, int(row), int(col));
                    centre(icon_x, icon_y - SkillBar::kIcon, SkillBar::kIcon, SkillBar::kIcon);
                }
            for (const int x : { SkillBar::kButtonLeftX, SkillBar::kButtonRightX }) centre(x, int(kScreenHeight) - SkillBar::kIcon, SkillBar::kIcon, SkillBar::kIcon);
        }
        if (tree_open) {                                                // the tab's skills and the three tabs
            const auto& list = scene->rules.class_skills[std::size_t(std::max(character.character_class, 0))];
            for (const auto& class_skill : list)
                if (class_skill.page == tree_tab)
                    if (const auto [icon_x, icon_y] = skill_icon_at(class_skill); icon_x > -1000) centre(icon_x, icon_y - 0x30, 0x30, 0x30);
            for (const int top : { kTreeB - 0x174, kTreeB - 0x108, kTreeB - 0x9c }) centre(kTreeR - 0x58, top, 0x58, 0x6b);
        }
        if (tree_open) {
            const auto close = skill_tree_close(character.character_class, tree_tab);
            centre(close.left, close.bottom - 34, 34, 34);
        }
        if (char_open && character.stats.get(d2d::d2s::kStatPts) > 0)  // the stat buttons
            for (const auto& button : kStatButtons) centre(kCharPanelX + button.x, kCharPanelY + button.y - 22, 40, 22);
        if (quest_log.open) {                                           // the acts' tabs, the quests, Close and the last quest
            for (int act = 0; act < (character.expansion ? 5 : 4); ++act) centre(kCharPanelX + act * (character.expansion ? 0x40 : 0x50), kCharPanelY, character.expansion ? 0x40 : 0x50, 0x1c);
            for (const auto& slot : kQuestSlot) centre(kCharPanelX + slot.hit_x, kCharPanelY + slot.hit_y, 0x38, 0x34);
            centre(kCharPanelX + 0x116, kCharPanelY + 0x188, 0x24, 0x22);
            centre(kCharPanelX + 0xe6, kCharPanelY + 0x187, 0x1e, 0x21);
        }
        if (waypoint.open) {                                            // the open acts' tabs, the activated rows, Cancel
            for (int act = 0; act < (character.expansion ? 5 : 4); ++act)
                if (waypoint_act_open(character.header, act)) centre(kCharPanelX + act * (character.expansion ? 64 : 80), 60, character.expansion ? 64 : 80, 30);
            const auto& rows = scene->waypoint_levels[std::size_t(waypoint.tab)];
            for (std::size_t i = 0; i < rows.size() && i < 9; ++i)
                if (character.header.waypoint(character.header.active_difficulty(), rows[i].waypoint)) centre(kCharPanelX + 17, 60 + kWpHitTop[i], 280, 30);
            centre(kCharPanelX + 0x111, 60 + 0x183, 0x24, 0x22);
        }
        if (net_game && net_game->trade.state != 0)                     // a trade's buttons, gold and our offer's cells
            for (const auto& box : trade_boxes(*scene, net_game->trade.state)) centre(box[0], box[1], box[2] - box[0], box[3] - box[1]);
        if (belt_up.shown) {                                            // the belt's boxes
            const auto& belt = scene->belts[std::size_t(belt_index(*scene, character.items))];
            for (int box = 0; box < belt.boxes; ++box) {
                const auto& edges = belt.box[std::size_t(box)];
                centre(edges[0], edges[2], edges[1] - edges[0], edges[3] - edges[2]);
            }
        }
        if (npc_menu.npc >= 0 && store.npc < 0) {                      // the lines you can choose
            int base = npc_menu.y;
            for (const auto& line : npc_menu.lines) {
                base += line.height;
                if (!line.header) points.push_back({ npc_menu.x + npc_menu.box_width / 2, base - 4 });
            }
        }
        if (store.npc >= 0) {
            if (held) centre(96, 123, 10 * 29, 10 * 29);
            else
                for (const auto& stock : store.tabs[std::size_t(store.tab)]) {
                    const auto [width, height] = d2d::rules::item_size(scene->rules, stock.code);
                    centre(96 + stock.column * 29, 123 + stock.row * 29, width * 29, height * 29);
                }
        }
        return points;
    }

// The inventory item under the cursor, or nullptr. Not the stash, the cube or the belt.
auto ClientSession::bag_at(int mouse_x, int mouse_y) const -> const d2d::d2s::Item* {
        if (!scene || !inv_open) return nullptr;
        const auto& inventory = touch_enabled ? touch_inv_layout() : scene->inv_layout[std::size_t(std::max(character.character_class, 0))];
        for (const auto& item : character.items) {
            if (item.location != d2d::d2s::item_location::kStored || item.panel != d2d::d2s::item_panel::kInventory) continue;
            const auto rect = grid_rect(*scene, inventory, item);
            if (mouse_x >= rect[0] && mouse_x < rect[0] + rect[2] && mouse_y >= rect[1] && mouse_y < rect[1] + rect[3]) return &item;
        }
        return nullptr;
    }

// A store's X buys the stock under the cursor. Selling is Hold A, so X does not sell.
auto ClientSession::pad_trade(int mouse_x, int mouse_y) -> void {
        if (store.npc < 0 || !scene) return;
        if (const int stock = store_item_at(*scene, store, mouse_x, mouse_y, touch_store_panel_x()); stock >= 0) buy_stock(stock);
    }

/**
 * Resolve the hovered item availability using the shared item-use policy and current player state.
 * The result supplies both inventory prompts and item dispatch.
 */
auto ClientSession::item_use(const d2d::d2s::Item& item) const -> ItemUse {
    const bool potion = potion_code(item.code) || (scene && scene->rules.potions.contains(item.code));
    const bool unidentified = std::ranges::any_of(character.items, [&](const auto& carried) { return carried.id != item.id && !carried.identified; });
    return item_use_action(item.code, item.quantity, potion, level && d2d::rules::level_ids::is_town(level->id), view.dead, unidentified);
}

// The pad's Drop, inventory only. A shop's X stays Buy. The item in hand drops.
// A bag item is picked up and dropped in that order: if the pick-up is refused the drop matches nothing.
// A joined game skips that pair. The drop packet needs a cursor the pickup has not filled yet.
auto ClientSession::pad_drop(int mouse_x, int mouse_y) -> void {
        if (store.npc >= 0 || !inv_open) return;
        if (held) { send(cmd::Drop{ held->id }); return; }
        if (!pad_drops_from_bag(net_game != nullptr)) return;
        if (const d2d::d2s::Item* item = bag_at(mouse_x, mouse_y)) {
            send(cmd::ToCursor{ item->id });
            send(cmd::Drop{ item->id });
        }
    }

/**
 * Update controller hold actions and contextual inventory/shop hints. Hold-to-sell and field-use
 * state are handled separately so prompts describe the available action.
 */
auto ClientSession::drive_pad_hold(Mouse& mouse, float seconds) -> void {
        pad_hold_text.clear();
        pad_hold_fraction = 0.f;
        const d2d::d2s::Item* item = bag_at(mouse.x, mouse.y);
        PadHoldQuery query;
        query.shop = store.npc >= 0;
        query.gamble = store.gamble;
        query.identify = identify_with >= 0;
        query.imbue = use_item.open();
        query.hand_empty = !held;
        query.bag = item != nullptr;
        query.store_mode = store.mode;
        if (item && scene && world.game_data) {
            query.sellable = d2d::rules::sellable(scene->rules, *item);
            query.potion = potion_code(item->code) || scene->rules.potions.contains(item->code);
            const int save_cls = std::max(character.character_class, 0);
            const int level_needed = d2d::game::required_level(*world.game_data, *item, save_cls);
            const auto worn_by = d2d::game::wearer(*world.game_data, save_cls, character.items, character.stats);
            query.equippable = d2d::rules::bag_equip_slot(scene->rules, character.items, held, item->id, worn_by, level_needed) >= 0;
        }
        query.equippable = pad_hold_can_equip(net_game != nullptr, query.equippable);
        PadHoldKind kind = pad_hold_button(query, pad_south_down, pad_rt_down);
        if (!pad_south_down && !pad_rt_down && pad_hold.armed) kind = PadHoldKind(pad_hold.context);
        const bool eligible = kind != PadHoldKind::None;
        const int item_id = item ? item->id : -1;
        if (kind == PadHoldKind::Sell) pad_hold.delay = pad::kHoldSellSeconds;
        else if (kind == PadHoldKind::Equip) pad_hold.delay = pad::kHoldEquipSeconds;
        else pad_hold.delay = pad::kHoldFillSeconds;
        const bool button_down = pad_south_down || (pad_rt_down && kind == PadHoldKind::FillOne);
        const bool edge = pad_south_down ? pad_south_edge : pad_rt_edge;
        if (!inv_open || (pad_hold.armed && !button_down && pad_hold.context != int(kind))) {
            pad_hold.clear();
            return;
        }
        const hold_confirm::Step step = pad_hold.step(edge, button_down, eligible, item_id, int(kind), seconds);
        const bool tracking = pad_hold.armed && !pad_hold.cancelled;
        if (tracking || step == hold_confirm::Step::Click || step == hold_confirm::Step::Act) mouse.press_this_frame = false;
        const bool can_potion = query.potion && query.bag && query.hand_empty && !query.shop && !query.identify && !query.imbue;
        const bool can_equip = query.equippable && query.bag && query.hand_empty && !query.shop && !query.identify && !query.imbue;
        const bool can_sell = query.sellable && query.bag && query.hand_empty && query.shop && !query.gamble && !query.identify && !query.imbue
                              && query.store_mode != 1 && query.store_mode != 3;
        if (pad_playing && query.shop && query.hand_empty && scene &&
            store_item_at(*scene, store, mouse.x, mouse.y, touch_store_panel_x()) >= 0) {
            const auto& pair = pad_config.bindings[pad::Action::Trade];
            const auto button = pair[0] != pad::Bindings::kNone ? pair[0] : pair[1];
            if (button != pad::Bindings::kNone)
                pad_hold_text = std::string(pad::label(pad_family, button)) + " to buy";
        }
        const auto label_of = [&](pad::Action action) {
            const auto& pair = pad_config.bindings[action];
            return std::string(pad::label(pad_family, pair[0] != pad::Bindings::kNone ? pair[0] : pair[1]));
        };
        if (pad_playing && identify_with >= 0) {
            const bool valid = item && item->id != identify_with && !item->identified;
            pad_hold_text = identify_prompt(pad_config.bindings, pad_family, valid);
        } else if (pad_playing && item && query.hand_empty && !query.imbue) {
            const auto use = item_use(*item);
            // A handheld's Interact in a panel is its X (main.cpp: it has no right stick to click).
            if (!use.label.empty()) pad_hold_text = (use.kind == ItemUseKind::None ? "" : (g_world_only ? std::string("X") : label_of(pad::Action::Interact)) + " . ") + std::string(use.label) + "  ";
        }
        if (pad_shows_hold_cue(pad_playing, can_potion, can_equip, can_sell)) {
            if (tracking) pad_hold_fraction = pad_hold.fraction();
            const std::string_view aye = pad::label(pad_family, pad::Button::South);
            const std::string_view trigger = pad::label(pad_family, pad::Button::RightTrigger);
            if (can_potion) pad_hold_text += std::string("Hold ") + std::string(aye) + " to fill belt.  Hold " + std::string(trigger) + " to belt this.";
            else if (can_sell) pad_hold_text += std::string("Hold ") + std::string(aye) + " to sell";
            else pad_hold_text += std::string("Hold ") + std::string(aye) + " to equip";
        }
        if (step == hold_confirm::Step::Click && scene) {
            const auto click = item_cursor_command(*scene, character.items, held, std::max(character.character_class, 0),
                                                    { inv_open, stash_open, cube_open, belt_open, character.expansion }, mouse.x, mouse.y);
            if (click.cmd) send(*click.cmd);
        } else if (step == hold_confirm::Step::Act && item) {
            if (kind == PadHoldKind::Sell) send(cmd::Sell{ item->id });
            else if (kind == PadHoldKind::Equip) send(cmd::EquipFromBag{ item->id });
            else if ((kind == PadHoldKind::Fill || kind == PadHoldKind::FillOne) && scene) {
                auto trial = character.items;
                const int boxes = scene->belts[std::size_t(belt_index(*scene, character.items))].boxes;
                std::vector<int> moved;
                const auto try_item = [&](int carried_id) {
                    if (d2d::rules::auto_belt(scene->rules, trial, carried_id, boxes)) moved.push_back(carried_id);
                };
                const auto is_potion = [&](std::string_view code) {
                    return potion_code(code) || scene->rules.potions.contains(std::string(code));
                };
                try_item(item->id);
                if (kind == PadHoldKind::Fill)
                    for (const auto& carried : character.items)
                        if (carried.id != item->id && is_potion(carried.code)) try_item(carried.id);
                for (const int carried_id : moved) send(cmd::AutoBelt{ carried_id });
            }
        }
    }

auto ClientSession::tip_env() const -> d2d::rules::CalcEnv {
        d2d::rules::CalcEnv env{ [this](int id) { return d2d::game::skill_base_level(*scene, character, id); },
                                 [this](int id) { return skillbar.level(id); },   // with the skill shrine's +all skills
                                 {}, int(character.stats.get(d2d::d2s::kLevel)), nullptr };
        auto sum = std::make_shared<d2d::rules::StatSum>();
        for (const auto& [stat, value] : view.stat_sum)
            if (stat >= 0 && std::size_t(stat) < sum->size()) (*sum)[std::size_t(stat)] = value;
        env.stat = [stat_sum = std::move(sum)](int id) { return id >= 0 && std::size_t(id) < stat_sum->size() ? int((*stat_sum)[std::size_t(id)]) : 0; };
        return env;
    }

auto ClientSession::pad_back(int mouse_x, int mouse_y) const -> bool {
        if (gold_box) return true;                                   // the gold box: B is its Cancel
        if (!scene || held || !(stash_open || cube_open)) return false;
        const auto click = item_cursor_command(*scene, character.items, held, std::max(character.character_class, 0),
                                            { inv_open, stash_open, cube_open, belt_up.shown, character.expansion }, mouse_x, mouse_y);
        return !(click.cmd && std::holds_alternative<cmd::ToCursor>(*click.cmd));
    }

// The field's View: the skill wheel, or closes it when it is open.
auto ClientSession::pad_open_picker() -> void {
        if (skillbar.picking == 3) { close_assignment(); return; }
        if (!pad_field() && skillbar.picking != 0) return;
        open_assignment(0);
    }

// A store's shoulders: the next tab with stock on it, that way round.
/**
 * Return the active panel in shoulder-navigation order, or -1 when none of those panels is open.
 */
auto ClientSession::pad_panel() const -> int {
        if (controls.open || stash_open || cube_open || store.npc >= 0 || waypoint.open || npc_menu.npc >= 0 || speech.npc >= 0 || help.open || skillbar.picking) return -1;
        if (game_menu.open) return 5;
        if (tree_open) return 4;
        if (inv_open) return 3;
        if (char_open) return 2;
        if (quest_log.open) return 1;
        if (party.open) return 0;
        return -1;
    }

/**
 * Cycle open gameplay panels with the shoulder inputs, preserving classic/store tab behavior.
 * Refuse a panel switch while item, identification, imbue or gold transactions are pending.
 */
auto ClientSession::pad_tab(int step) -> void {
        if (store.npc < 0) {
            const int current = pad_panel();
            if (current < 0 || held || identify_with >= 0 || use_item.open() || gold_box) return;
            // A handheld's round has the inventory before the character, as its Start list does.
            // The party's panel only in a game with others (alone it is an empty page).
            static constexpr std::array<int, 6> kHandheldRound = { 0, 1, 3, 2, 4, 5 };
            const std::span<const int> round = net_game || lan_client ? std::span<const int>(kHandheldRound) : std::span<const int>(kHandheldRound).subspan(1);
            const auto found = std::ranges::find(round, current);
            const int place = found == round.end() ? 0 : int(found - round.begin()), count = int(round.size());
            const int next = g_world_only ? round[std::size_t((place + (step > 0 ? 1 : count - 1)) % count)] : (current + (step > 0 ? 1 : 5)) % 6;
            if (game_menu.open) close_game_menu();
            inv_open = char_open = tree_open = quest_log.open = party.open = false;
            inv_close_down = char_close_down = tree_close_down = false;
            if (next == 0) party.open = true;
            if (next == 1) toggle_quest_log();
            if (next == 2) char_open = true;
            if (next == 3) inv_open = true;
            if (next == 4) tree_open = true;
            if (next == 5) { open_game_menu(); game_menu.show(1); }
            sync_panel_cam();
            return;
        }
        for (int i = 1; i < 4; ++i)
            if (const int tab = ((store.tab + step * i) % 4 + 4) % 4; !store.tabs[std::size_t(tab)].empty()) { store.tab = tab; return; }
    }

}  // namespace d2d::client

namespace d2d::client {

// A handheld: the belt slot just used is named on the top screen a moment (draw_view), from what's in its column now.
auto ClientSession::note_belt(int column) -> void {
    if (!g_world_only || !scene) return;
    const auto drunk = std::ranges::find_if(character.items, [&](const d2d::d2s::Item& item) { return item.location == d2d::d2s::item_location::kBelt && item.column == column; });
    if (drunk == character.items.end()) {
        int in_belt = 0;
        for (const auto& item : character.items) in_belt += item.location == d2d::d2s::item_location::kBelt;
        d2d::log::info("belt note: nothing in column {} ({} belt items; view {})", column, in_belt,
                       std::ranges::count_if(view.items, [](const d2d::d2s::Item& item) { return item.location == d2d::d2s::item_location::kBelt; }));
        return;
    }
    const auto info = scene->rules.item_info.find(drunk->code);
    const auto text = info != scene->rules.item_info.end() && !info->second.namestr.empty() ? lookup_string(*scene, std::string_view(info->second.namestr)) : std::nullopt;
    belt_note = "Used " + (text ? u16_to_utf8(*text) : drunk->code);
    belt_note_at = std::max<std::uint32_t>(1, std::uint32_t(SDL_GetTicks()));
    d2d::log::info("belt note: {}", belt_note);
}

// A name tapped on the handheld's map: a route there over this level's walk grid, in half cells (8 ways, a diagonal only
// past two open sides), to the open cell nearest the name. An exit on the level's edge is walked on through.
auto ClientSession::start_map_walk(float act_x, float act_y, const std::string& name, bool exit) -> bool {
    map_walk = {};
    if (!level || !scene) return false;
    const auto& hero = focused().player;
    constexpr float kStep = 0.5f;
    const float width = float(level->ds1.width()), height = float(level->ds1.height());
    const int columns = int(width / kStep), rows = int(height / kStep);
    if (columns <= 0 || rows <= 0) return false;
    const float goal_x = act_x - float(level->world_x), goal_y = act_y - float(level->world_y);
    const auto open = [&](int column, int row) {
        return column >= 0 && row >= 0 && column < columns && row < rows
            && !level->unit_blocked((float(column) + 0.5f) * kStep, (float(row) + 0.5f) * kStep);
    };
    const int start_column = std::clamp(int(hero.x / kStep), 0, columns - 1), start_row = std::clamp(int(hero.y / kStep), 0, rows - 1);
    std::vector<int> from(std::size_t(columns) * std::size_t(rows), -1);
    std::deque<int> queue;
    const int start = start_row * columns + start_column;
    from[std::size_t(start)] = start;
    queue.push_back(start);
    int best = start;
    float best_apart = std::hypot((float(start_column) + 0.5f) * kStep - goal_x, (float(start_row) + 0.5f) * kStep - goal_y);
    while (!queue.empty()) {
        const int at = queue.front();
        queue.pop_front();
        const int column = at % columns, row = at / columns;
        if (const float apart = std::hypot((float(column) + 0.5f) * kStep - goal_x, (float(row) + 0.5f) * kStep - goal_y); apart < best_apart - 0.01f) {
            best = at;
            best_apart = apart;
        }
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                if (!dx && !dy) continue;
                const int c = column + dx, r = row + dy;
                if (!open(c, r) || (dx && dy && (!open(column + dx, row) || !open(column, row + dy)))) continue;
                const int index = r * columns + c;
                if (from[std::size_t(index)] >= 0) continue;
                from[std::size_t(index)] = at;
                queue.push_back(index);
            }
    }
    for (int at = best; at != start; at = from[std::size_t(at)])
        map_walk.path.emplace_back((float(at % columns) + 0.5f) * kStep, (float(at / columns) + 0.5f) * kStep);
    std::ranges::reverse(map_walk.path);
    // An exit on the edge: on through it, straight out of the level.
    const bool on_edge = goal_x <= 1.f || goal_y <= 1.f || goal_x >= width - 1.f || goal_y >= height - 1.f;
    map_walk.cross = exit && on_edge && best_apart < 6.f;
    if (map_walk.cross) {
        map_walk.out_x = goal_x <= 1.f ? -4.f : goal_x >= width - 1.f ? width + 4.f : goal_x;
        map_walk.out_y = goal_y <= 1.f ? -4.f : goal_y >= height - 1.f ? height + 4.f : goal_y;
    }
    map_walk.level_id = level->id;
    map_walk.name = name;
    map_walk.exit = exit;
    map_walk.goal_x = act_x;
    map_walk.goal_y = act_y;
    map_walk.started = map_walk.progress_at = std::uint32_t(SDL_GetTicks());
    map_walk.progress_x = hero.x;
    map_walk.progress_y = hero.y;
    d2d::log::info("map walk: to {} ({:.1f}, {:.1f}): {} steps, ends {:.1f} cells from it{}", name, goal_x, goal_y, map_walk.path.size(), best_apart,
                   map_walk.cross ? ", then across" : "");
    if (map_walk.path.empty() && !map_walk.cross) { map_walk = {}; return false; }
    belt_note = "Walking to " + name + "  (Circle Pad: stop)";
    belt_note_at = std::max<std::uint32_t>(1, std::uint32_t(SDL_GetTicks()));
    return true;
}

// Each frame while a map walk is on: a point of its route a little ahead, as a held mouse would. The stick, a death,
// another level or a panel ends it; stuck 2 s it plans again once, then gives up and says so.
auto ClientSession::drive_map_walk(const UnitState& unit, bool dead, bool field, const Send& out) -> bool {
    if (map_walk.level_id < 0) return false;
    const auto stop = [&](const char* why) {
        d2d::log::info("map walk: to {} ended ({})", map_walk.name, why);
        map_walk = {};
        out(cmd::Move{ unit.x, unit.y, true });
        return false;
    };
    if (!level || level->id != map_walk.level_id) {      // across: arrived
        d2d::log::info("map walk: to {} ended (into the next area)", map_walk.name);
        map_walk = {};
        return false;
    }
    if (dead || !field || pad.move.active) { map_walk = {}; return false; }   // the stick's own walk takes over
    const std::uint32_t now = std::uint32_t(SDL_GetTicks());
    // Where along the route the hero is: the nearest point of the next 16 (a straight walk cuts its corners), then on
    // past any it stands at.
    if (map_walk.next < map_walk.path.size()) {
        std::size_t nearest = map_walk.next;
        float nearest_apart = 1e9f;
        for (std::size_t at = map_walk.next; at < std::min(map_walk.path.size(), map_walk.next + 16); ++at)
            if (const float apart = std::hypot(map_walk.path[at].first - unit.x, map_walk.path[at].second - unit.y); apart < nearest_apart) { nearest = at; nearest_apart = apart; }
        map_walk.next = nearest;
    }
    while (map_walk.next < map_walk.path.size()
           && std::hypot(map_walk.path[map_walk.next].first - unit.x, map_walk.path[map_walk.next].second - unit.y) < 0.7f) ++map_walk.next;
    if (map_walk.next >= map_walk.path.size() && !map_walk.cross) {
        // A cave mouth, stairs or a door named on the map: in through it, as A on it does (the prompt names it only when
        // the hero faces it, and a tester arrived facing away: one tap means going there).
        if (map_walk.exit) {
            const float goal_x = map_walk.goal_x - float(level->world_x), goal_y = map_walk.goal_y - float(level->world_y);
            for (const auto& warp : level->warps)
                if (std::hypot(warp.x - goal_x, warp.y - goal_y) < 3.f) {
                    const auto [click_x, click_y] = d2d::game::World::warp_click_spot(warp);
                    d2d::log::info("map walk: to {}: in through it", map_walk.name);
                    map_walk = {};
                    pad.walking = false;                  // else the next frame's centred stick sends a stop, and the hero stays out
                    out(cmd::Move{ click_x, click_y, true });
                    return false;
                }
        }
        return stop("there");
    }
    if (now - map_walk.progress_at >= 2000) {
        if (std::hypot(unit.x - map_walk.progress_x, unit.y - map_walk.progress_y) < 0.5f) {
            const auto& point = map_walk.path[std::min(map_walk.next, map_walk.path.size() - 1)];
            d2d::log::info("map walk: no headway at {:.1f}, {:.1f}; step {} of {} at {:.1f}, {:.1f}; mode {}", unit.x, unit.y, map_walk.next, map_walk.path.size(), point.first, point.second, unit.mode);
            if (map_walk.replans >= 1) {
                belt_note = "Can't find a way to " + map_walk.name;
                belt_note_at = std::max<std::uint32_t>(1, now);
                return stop("stuck");
            }
            const std::string name = map_walk.name;
            const float goal_x = map_walk.goal_x, goal_y = map_walk.goal_y;
            const bool exit = map_walk.exit;
            if (!start_map_walk(goal_x, goal_y, name, exit)) return false;
            map_walk.replans = 1;
            return true;
        }
        map_walk.progress_at = now;
        map_walk.progress_x = unit.x;
        map_walk.progress_y = unit.y;
    }
    // The farthest point of the route the hero can walk to straight (up to 12 ahead): a fresh walk only when that moves
    // on, or the one aimed at is near. A fresh walk every half cell restarted the walk each frame: a crawl (2 cells in 4 s).
    const auto straight = [&](float to_x, float to_y) {
        const float apart = std::hypot(to_x - unit.x, to_y - unit.y);
        for (float t = 0.25f; t < apart; t += 0.25f)
            if (level->unit_blocked(unit.x + (to_x - unit.x) * t / apart, unit.y + (to_y - unit.y) * t / apart)) return false;
        return true;
    };
    int aim = -2;
    if (map_walk.next < map_walk.path.size()) {
        aim = int(map_walk.next);
        for (std::size_t ahead = map_walk.next + 1; ahead < std::min(map_walk.path.size(), map_walk.next + 12); ++ahead)
            if (straight(map_walk.path[ahead].first, map_walk.path[ahead].second)) aim = int(ahead);
    }
    const float x = aim >= 0 ? map_walk.path[std::size_t(aim)].first : map_walk.out_x;
    const float y = aim >= 0 ? map_walk.path[std::size_t(aim)].second : map_walk.out_y;
    const bool near_aimed = map_walk.aimed >= 0 && std::size_t(map_walk.aimed) < map_walk.path.size()
        && std::hypot(map_walk.path[std::size_t(map_walk.aimed)].first - unit.x, map_walk.path[std::size_t(map_walk.aimed)].second - unit.y) < 1.2f;
    const bool fresh = map_walk.aimed == -1 || (aim == -2) != (map_walk.aimed == -2) || (aim >= 0 && (aim - map_walk.aimed >= 4 || near_aimed));
    if (pad.run_sent != 1) { out(cmd::Run{ true }); pad.run_sent = 1; }
    if (fresh) {
        out(cmd::Move{ x, y, true });
        map_walk.aimed = aim;
    }
    pad.walking = true;
    return true;
}

}  // namespace d2d::client
