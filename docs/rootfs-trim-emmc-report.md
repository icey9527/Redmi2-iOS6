# Redmi2-iOS6 eMMC rootfs 精简审计与方案 (2027-01-01)

基线 review/20270101。脚本暂存 `rootfs_trim_emmc.sh`（待确认后入仓 tools/ 推 feat/rootfs-trim-emmc）。

## 旧 rootfs_trim.sh 风险审计（530MB md0 锁屏专用，eMMC 日用不可直接用）
不建议删（日用会坏）：
- 全部系统 App 只留 Setup/Preferences/kbd：电话/信息/相机/照片/音乐/Safari/时钟/备忘录全没，日用残废。
- STHeiti-*.ttc：中文方框（已知教训）。Hiragino 等可删但中文必须留 STHeiti。
- TextInput 只留 en + 删 LinguisticData/mecabra/tokenizer/langid：中文输入法没了、候选/分词坏、打字卡死风险（已知教训）。
- Library/Wallpaper、Library/Ringtones 整目录删：SpringBoard 黑底、铃声/闹钟无声；应保留默认项。
- AppleColorEmoji@2x：emoji 方框（可接受但日用建议留）。
可安全删（新脚本保留这些删除）：
- PreinstalledAssets 186MB、Assistant/Siri、VoiceServices TTS/Recognition、CoreHandwriting CDModel、SportsWorkout voices、VoiceOverTouch、usr/standalone/update 基带固件、Developer、GameKit artwork、GeoServices shieldpack、CoreLocation factory.db、非中英字体/TextInput、ProofReader 非英文 lproj（新脚本未默认动 framework lproj，TRIM_LPROJ 仅 App 内 opt-in）。
build_rootfs.sh 既有处理不回退：keybagd job 删除（surnia_keybag 替代）、VirtualAudio.plugin 移 HAL.surnia-off、hfs_perms.py 属主/权限校验、fstab（eMMC 须 disk0s1，旧 md0 不可套用）、530m 尺寸/无 journal 新建卷不可套用 eMMC（必须保留 journal，hfsx_journal.sh --check）。

## 新方案 rootfs_trim_emmc.sh
参数 DRY_RUN=1 默认、KEEP_LANG=zh_CN,en、KEEP_APPS（空=全留，Setup/Preferences/kbd 永留）、TRIM_LPROJ=0、TRIM_DAEMONS=0/1/2、MANIFEST。守卫：SystemVersion、fstab 精确 disk0s1、dyld cache/STHeiti/TextInput 存在才跑。Daemon 改名 .bak 可回滚不删。删前 du 记 manifest。
体积估算（无 IPSW 实测，--estimate；Preinstalled 186MB 为旧脚本实测注）：总省约 450-750MB / 4GB 卷；gzip/sparse 实际以真镜像 dry-run du 为准。原镜像 887MB gz / 1.24GB sparse / 4GB 卷，精简后预计 gz 再降约 300-550MB（估算，待实测）。
验证：sh -n 过；--estimate 过；假树 dry-run 过（中文 TextInput/STHeiti/SpringBoard plist 未动，awdd 仅 manifest，文件未删）。

## LaunchDaemons（TRIM_DAEMONS）
Tier1 安全禁用：OTACrashCopier/OTATaskingAgent/mobile.softwareupdated/softwareupdateservicesd/appsupport.cplogd/apsd.tcpdump.*/marcoagent/DumpPanic/awdd/daily/adid/printd/assitivetouchd/SubmitDiagInfo — OTA/诊断/广告已失效，不影响 SpringBoard/Settings/keybag/USB/Wi-Fi。
Tier2 谨慎（=2 才动）：apsd(推送/iMessage)、atc(iTunes同步，USB 修好恢复)、gamed、itunescloudd/itunesstored、AOSNotification、dataaccessd、assistantd(Siri/听写)、searchd(Spotlight)、syncdefaultsd/mstreamd/passd/ubd(iCloud/Passbook 已停)。
永不动：fairplayd/installd/BTServer/mediaserverd/configd/wifid/networkd/mDNSResponder/backboardd/SpringBoard/powerd/lockdownd/CommCenter/syslogd/mobileassetd/securityd/accountsd/fseventsd/notifyd/distnoted，以及 locationd/imagent/identityservicesd/accessoryd/aggregated（GPS/耳机/麦克风 bring-up 中）。
注：backupd 在 iOS6 名为 MobileBackup 相关，按 Tier2 iCloud 类处理，未单列删除。

## 待确认
克隆目录触发执行风险检查，未在仓内改文件/未推分支。确认后：脚本入 tools/rootfs_trim_emmc.sh + 本报告入 docs/，推 feat/rootfs-trim-emmc，不合 main/debug。真机验证顺序：dry-run manifest → DRY_RUN=0 → hfs_perms.py --check → hfsx_journal.sh --check → 写 p30 → 开机中文/打字/Wi-Fi/USB/相机/声音逐项验 → daemon 分批。
