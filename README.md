# LastStand（背水一战）

本 Mod 是对游戏 **《未知伤亡》（Casualties: Unknown，简称 CU）** 同名机制“背水一战”（Last Stand）的搬运与致敬。基于 **RE_Kenshi** 实现：当玩家当前操控的小队成员遭到致命伤害即将死亡时，有概率触发一次戏剧性的“背水一战”演出——镜头拉近聚焦主角、从鬼门关抢回一口气，并获得短暂爆发与持续 25 秒的高额免伤和跑速加成，撑过最危险的那几秒完成反杀或撤离。  
<sub>A port and homage to the namesake "Last Stand" mechanic from **Casualties: Unknown (CU)**. Powered by **RE_Kenshi**, when a member of your active squad takes fatal damage, they have a chance to trigger a dramatic "Last Stand"—focusing the camera, pulling them back from death's door with a brief combat burst plus 25 seconds of massive damage reduction and speed boost to turn the tide or escape.</sub>

> **前置需求**：需要先安装 **RE_Kenshi**（0.3.5 或更高版本），并在游戏启动器或模组列表中启用 `LastStand`。  
> <sub>**Requirement**: Requires **RE_Kenshi** (0.3.5 or newer) with `LastStand` enabled in the launcher / mod list.</sub>

---

## 实际效果 <sub>Features</sub>

### 1. 什么时候会触发？ <sub>When Does It Trigger?</sub>
* **生效范围**：仅对玩家**当前激活小队**的成员生效；每个角色在同一个存档内默认**最多触发一次**（触发过后再次濒死就会正常死亡）。  
  <sub>**Scope**: Applies only to members of your currently active squad. By default, each character can trigger it once per save/load before dying normally on the next fatal blow.</sub>
* **人多靠实力，人少拼绝境**：  
  * 小队站着的清醒人数 **大于 4 人**时，主要看角色自身有多能打——综合属性越强，触发概率越高（大约 **5% ~ 40%**），普通炮灰很难触发。  
  * 小队清醒人数降到 **4 人及以下**时，触发概率会随减员一路飙升（从 **55%** 起步叠加综合属性加成），打到全队只剩**最后 1 人**站着时直接 **100% 必触发**。  
  <sub>**Skill in Numbers, Desperation at the End**: With more than 4 conscious squad members, trigger chance scales with overall skill (5%–40%). At 4 or fewer conscious members, the base chance climbs from 55% (plus skill bonus) all the way to a guaranteed 100% for the last standing survivor.</sub>
* **不吵人的全局冷却**：默认真实时间 **3 分钟**内全队最多触发一次，避免大部队开团时接连黑屏打断节奏；但如果全队已经倒得只剩**最后 1 个**站着的人，会无视冷却保底拉他一把。  
  <sub>**Global Cooldown**: Defaults to one trigger per 3 real-time minutes across the squad to avoid cutscene spam in large battles, while always bypassing cooldown for the final standing survivor.</sub>

### 2. 触发后角色会获得什么？ <sub>What Happens on Trigger?</sub>
* **自动切镜接管**：游戏瞬间暂停，系统自动选中触发角色并拉近镜头锁定跟随，画面亮起后可以直接接管微操。  
  <sub>**Camera & Selection**: Pauses immediately, selects the character, zooms in close, and locks camera follow so you can take control right away.</sub>
* **强行续命急救**：  
  * 全身已有部位低于 `50` 血的伤势直接拉回 `50` 血（高于 `50` 的部位不受影响；已经断掉的四肢不会恢复）。  
  * 大幅压低致命出血，未包扎的锐伤自动包扎 **90%**、全身流血速度缩减 **90%**，血液直接回满。  
  * 施加极短的 **0.1 秒**晕眩（播完演出恢复时间后几乎立刻能重新爬起来动作）。  
  <sub>**Emergency Recovery**: Raises existing body parts below 50 HP to 50 (leaving higher parts intact and severed limbs unchanged), bandages 90% of unbandaged cut damage, reduces bleed rate by 90%, refills blood, and applies a brief 0.1s KO timer.</sub>
* **起身 3 秒瞬间爆发**：时间恢复流动后的前 **3 个游戏秒**内，临时获得 **+150 敏捷**和 **+150 韧性**，防止刚爬起来还没来得及格挡就被乱刀劈晕。  
  <sub>**3-Second Startup Burst**: For the first 3 unpaused in-game seconds, grants temporary +150 Dexterity and +150 Toughness to survive immediate follow-up hits.</sub>
* **25 秒绝地护体**：从时间恢复流动起持续 **25 个游戏秒**，获得初始 **+1000% 全伤害减免** 与 **+200% 跑速加成**（并无视 50 血伤腿带来的减速），随后在 25 秒内平滑消退回正常状态。  
  <sub>**25-Second Decaying Buff**: Grants +1000% damage reduction and +200% run speed (ignoring 50-HP leg injury slowdowns), linearly decaying over 25 in-game seconds.</sub>

### 3. 触发时的演出流程 <sub>Cutscene Sequence</sub>
1. **黑屏暂停（前 2 秒）**：游戏自动暂停、环境音效压低到 10%，伴随低笑与心跳声切入纯黑画面，同时把镜头暗中切到主角身上。  
   <sub>**Blackout (0.0s–2.0s)**: Pauses the game, ducks game audio to 10%, fades in the laugh/heartbeat sounds over a pure black screen, and shifts the camera onto the character.</sub>
2. **幻象浮现（2.0s ~ 6.7s）**：伴随低沉嗡鸣声，屏幕渐显出闪烁画面，同时周围游戏声音顺滑恢复。  
   <sub>**Vision & Swell (2.0s–6.7s)**: Plays the low drone while fading in flickering overlay frames as game audio smoothly returns to 100%.</sub>
3. **恢复战斗（6.7s 起）**：画面定格并解锁控制，游戏自动切回 **1 倍速**继续战斗，叠加画面在接下来 4 秒里慢慢淡出散去。  
   <sub>**Resume (6.7s+)**: Freezes the final frame, unpauses at 1x speed, and cleanly dissolves the overlay over 4 seconds.</sub>

---

## 自定义设置（`LastStand.ini`） <sub>Configuration</sub>

同目录下的 `LastStand.ini` 可以用记事本直接修改。**所有选项改完保存即可生效，不需要重启游戏**：  
<sub>Edit `LastStand.ini` in the same folder with any text editor. **All changes hot-reload automatically without restarting Kenshi:**</sub>

| 选项 <sub>Option</sub> | 默认值 <sub>Default</sub> | 说明 <sub>Description</sub> |
| --- | --- | --- |
| `InfiniteLastStand` | `0` | `0` = 每人每档限一次；`1` = 无限触发<br><sub>`0` = Once per character per save/load; `1` = Unlimited triggers</sub> |
| `AlwaysTrigger` | `0` | `1` = 无视概率与冷却，濒死必触发（测试/截图用）<br><sub>`1` = Always trigger at 100% chance and ignore cooldown (testing)</sub> |
| `GlobalCooldownSec` | `180` | 全局冷却（真实秒数，默认 180 秒 = 3 分钟）<br><sub>Global real-time cooldown in seconds across the squad</sub> |
| `LastMemberIgnoresCooldown` | `1` | `1` = 全队只剩最后 1 个清醒者时无视冷却<br><sub>`1` = Last standing squad member bypasses global cooldown</sub> |
| `FinalSurvivorsThreshold` | `4` | 清醒人数低于等于几人时进入高概率绝境区间<br><sub>Standing squad count threshold for high-chance desperation scaling</sub> |
| `BaseChanceMinPercent` | `5` | 人多时，最低综合属性的基础触发率（%）<br><sub>Min trigger chance (%) at 0 overall skill when above threshold</sub> |
| `BaseChanceMaxPercent` | `40` | 人多时，满级综合属性的基础触发率（%）<br><sub>Max trigger chance (%) at 100 overall skill when above threshold</sub> |
| `FinalSurvivorsStartPercent` | `55` | 刚进入最后几人区间时的保底触发率（%）<br><sub>Starting floor chance (%) when at the survivor threshold</sub> |
| `FinalSurvivorsSkillBonusPercent` | `25` | 最后几人区间里，综合属性额外能加成的最高概率（%）<br><sub>Max extra skill bonus (%) while inside the final survivors range</sub> |
| `FocusCameraOnTrigger` | `1` | `1` = 触发时自动选中角色并拉近镜头跟随<br><sub>`1` = Select character, zoom in, and lock camera follow on trigger</sub> |
| `BuffDurationSec` | `25.0` | 主护甲/移速加成持续的游戏秒数<br><sub>Duration of the main armor/speed buff in in-game seconds</sub> |
| `BuffArmorBonusMult` | `10.0` | 主免伤倍率（`10.0` = +1000%）<br><sub>Main armor bonus multiplier (`10.0` = +1000%)</sub> |
| `BuffSpeedBonusMult` | `2.0` | 主移速倍率（`2.0` = +200%）<br><sub>Main movement speed multiplier (`2.0` = +200%)</sub> |
| `BurstDurationSec` | `3.0` | 恢复时间后临时高敏捷/高韧性的持续游戏秒数<br><sub>Duration of the temporary Dex/Toughness burst after unpausing</sub> |
| `BurstDexterityBonus` | `150.0` | 爆发期临时增加的敏捷<br><sub>Extra Dexterity granted during the startup burst</sub> |
| `BurstToughnessBonus` | `150.0` | 爆发期临时增加的韧性<br><sub>Extra Toughness granted during the startup burst</sub> |

---

> 开发者或 AI Agent 如需查看源码结构、Hook 表、编译方法及底层避坑记录，请参阅 [README_AI.md](README_AI.md)。  
> <sub>For source architecture, hook tables, build instructions, and implementation notes, see [README_AI.md](README_AI.md).</sub>
