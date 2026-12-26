#include "core/spf_i18n.h"

#include "core/spf_core_internal.h"
#include "core/spf_ini_parser.h"
#include "core/spf_mod_program.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace spf {
using namespace core_internal;

// ============================================================================
// 1. LocalizedAlts & Canonical Language Normalization
// ============================================================================

void LocalizedAlts::Set(std::string_view lang_code, std::string text) {
    const std::string code = NormalizeLangCode(lang_code);
    if (code.empty() || code == "auto" || text.empty()) return;
    for (auto& kv : entries) {
        if (kv.first == code) {
            kv.second = std::move(text);
            return;
        }
    }
    entries.emplace_back(code, std::move(text));
}

const std::string* LocalizedAlts::Find(std::string_view lang_code) const {
    if (entries.empty()) return nullptr;
    const std::string code = NormalizeLangCode(lang_code);
    for (const auto& kv : entries) {
        if (kv.first == code) return &kv.second;
    }
    return nullptr;
}

std::string NormalizeLangCode(std::string_view raw) {
    std::string s = ToLowerAscii(TrimCopy(raw));
    for (char& c : s) {
        if (c == '_') c = '-';
    }
    if (s.empty() || s == "auto" || s == "system" || s == "default") return "auto";
    if (s == "zh" || s == "cn" || s == "chs" || s == "chinese" || s == "zh-cn" || s == "zh-sg" || s == "zh-hans") {
        return "zh";
    }
    if (s == "zh-tw" || s == "zh-hk" || s == "zh-mo" || s == "zh-hant" || s == "cht" || s == "tw" || s == "hk") {
        return "zh-tw";
    }
    if (s == "en" || s == "eng" || s == "english" || StartsWithIgnoreCase(s, "en-")) return "en";
    if (s == "ja" || s == "jp" || s == "jpn" || s == "japanese" || StartsWithIgnoreCase(s, "ja-")) return "ja";
    if (s == "ko" || s == "kr" || s == "kor" || s == "korean" || StartsWithIgnoreCase(s, "ko-")) return "ko";
    if (s == "ru" || s == "rus" || s == "russian" || StartsWithIgnoreCase(s, "ru-")) return "ru";
    // Preserve custom community language codes (e.g. "es", "fr", "de", "pt-br", "th")
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-') {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out.empty() ? "auto" : out;
}

BuiltinLang TryParseBuiltinLang(std::string_view canonical_code) {
    if (canonical_code == "zh") return BuiltinLang::ZhHans;
    if (canonical_code == "zh-tw") return BuiltinLang::ZhHant;
    if (canonical_code == "en") return BuiltinLang::En;
    if (canonical_code == "ja") return BuiltinLang::Ja;
    if (canonical_code == "ko") return BuiltinLang::Ko;
    if (canonical_code == "ru") return BuiltinLang::Ru;
    return BuiltinLang::Count;
}

std::string ResolveEffectiveLanguageCode(std::string_view lang_cfg) {
    const std::string norm = NormalizeLangCode(lang_cfg);
    if (norm != "auto") return norm;
#ifdef _WIN32
    const LANGID lid = GetUserDefaultUILanguage();
    const WORD primary = PRIMARYLANGID(lid);
    const WORD sub = SUBLANGID(lid);
    if (primary == LANG_CHINESE) {
        if (sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG ||
            sub == SUBLANG_CHINESE_MACAU) {
            return "zh-tw";
        }
        return "zh";
    }
    if (primary == LANG_JAPANESE) return "ja";
    if (primary == LANG_KOREAN) return "ko";
    if (primary == LANG_RUSSIAN) return "ru";
    return "en";
#else
    return "en";
#endif
}

namespace {

struct BuiltinLangMeta {
    const char* code;
    const char* native_name;
    const char* short_tag;
};

constexpr BuiltinLangMeta kBuiltinLangs[static_cast<size_t>(BuiltinLang::Count)] = {
    {"zh",    "简体中文",  "简中"},
    {"zh-tw", "繁體中文",  "繁中"},
    {"en",    "English",   "EN"},
    {"ja",    "日本語",    "日本語"},
    {"ko",    "한국어",    "한국어"},
    {"ru",    "Русский",   "RU"},
};

// ============================================================================
// 2. Embedded 6-Language UI String Table (zh-tw, ja, ko, ru keyed by English)
//    Note: zh & en return directly in O(1) without touching this table!
// ============================================================================

struct UiTrRow {
    const char* en;
    const char* zh_tw;
    const char* ja;
    const char* ko;
    const char* ru;
};

constexpr UiTrRow kBuiltinUiTable[] = {
    // --- Top navigation & chrome ---
    {"Global Rules", "全域規則", "全体ルール", "전역 규칙", "Общие правила"},
    {"No global logic mods loaded. Place standalone logic/physics/material mod.ini files under _SPF\\logic\\ and press F10 to reload.",
     "尚無全域規則 Mod。可將獨立邏輯/物理/材質 mod.ini 放入 _SPF\\logic\\ 目錄後按 F10 重新載入。",
     "全体ロジック Mod がありません。ロジック/物理/マテリアル用 mod.ini を _SPF\\logic\\ に配置して F10 で再読込してください。",
     "로드된 전역 로직 Mod가 없습니다. 로직/물리/머티리얼 mod.ini 파일을 _SPF\\logic\\ 폴더에 넣고 F10으로 새로고침하세요.",
     "Общие логические моды не загружены. Поместите mod.ini логики/физики/материалов в _SPF\\logic\\ и нажмите F10."},
    {"Material Slots & Opacity", "材質槽與透明度", "マテリアルスロット & 透明度", "머티리얼 슬롯 및 투명도", "Слоты материалов и прозрачность"},
    {"Reading active scene meshes. Click 'Refresh' on the left sidebar.",
     "正在讀取在場角色網格，可點擊左側「重新整理」按鈕。",
     "シーン内のメッシュを読み込んでいます。左サイドバーの「更新」をクリックしてください。",
     "현재 씬의 메시를 읽고 있습니다. 왼쪽 사이드바의 '새로고침'을 클릭하세요.",
     "Чтение активных мешей сцены. Нажмите «Обновить» на левой панели."},
    {"No character mods loaded. Place character mods with mod.ini in any detected mod folder (e.g. AuroraMods / ~mods / Mods) or import Paks in Settings, then press F10.",
     "未載入角色 Mod。請將含 mod.ini 的角色 Mod 放入已識別的 Mod 目錄（如 AuroraMods / ~mods / Mods，或在設定中匯入第三方 Pak）後按 F10 重新載入。",
     "キャラクター Mod がありません。mod.ini 付きの Mod を検出された Mod フォルダ（AuroraMods / ~mods / Mods など）に配置し、F10 を押してください。",
     "로드된 캐릭터 Mod가 없습니다. mod.ini가 포함된 Mod를 감지된 Mod 폴더(AuroraMods / ~mods / Mods 등)에 넣고 F10을 누르세요.",
     "Моды персонажей не загружены. Поместите моды с mod.ini в обнаруженную папку модов (AuroraMods / ~mods / Mods и т. д.) и нажмите F10."},
    {"This mod provides a custom UE Blueprint overlay. Click 'Open Custom UI' above to launch it.",
     "此 Mod 提供自訂 UE 藍圖浮窗，可點擊上方「開啟自訂介面」直接喚起。",
     "この Mod はカスタム UE ブループリント UI を備えています。上の「カスタム UI を開く」から起動できます。",
     "이 Mod는 커스텀 UE 블루프린트 오버레이를 제공합니다. 위의 '커스텀 UI 열기'를 클릭해 실행하세요.",
     "Этот мод содержит кастомный UE-оверлей. Нажмите «Открыть свой UI» выше для запуска."},
    {"No active mesh found for '%s' in the current scene. Switch to this character and click Refresh below.",
     "目前場景未偵測到「%s」的在場網格。切換到該角色出場後，點擊下方按鈕讀取即時材質槽。",
     "現在のシーンに「%s」のメッシュが見つかりません。このキャラに切り替えて下の更新ボタンを押してください。",
     "현재 씬에서 '%s'의 활성 메시를 찾지 못했습니다. 해당 캐릭터로 전환한 뒤 아래 새로고침을 누르세요.",
     "Активный меш для «%s» не найден в сцене. Переключитесь на этого персонажа и нажмите «Обновить»."},
    {"Refresh Material Slots", "重新整理材質槽", "マテリアルスロットを更新", "머티리얼 슬롯 새로고침", "Обновить слоты материалов"},
    {"Click 'Refresh' on the left sidebar to inspect live material slots.",
     "請點擊左側「重新整理」以讀取該角色的即時材質槽。",
     "左サイドバーの「更新」を押してライブマテリアルスロットを読み込んでください。",
     "왼쪽 사이드바의 '새로고침'을 눌러 실시간 머티리얼 슬롯을 확인하세요.",
     "Нажмите «Обновить» на левой панели для просмотра слотов материалов."},
    {"Light", "淺色", "ライト", "라이트", "Светлая"},
    {"Dark", "深色", "ダーク", "다크", "Тёмная"},
    {"Switch UI language (click to cycle; see Settings for full list & Auto)",
     "切換介面語言（點擊輪換，完整語言清單與自動偵測見設定）",
     "UI 言語を切替（クリックで循環、自動検出と一覧は設定へ）",
     "UI 언어 전환 (클릭하여 순환, 전체 목록 및 자동 감지는 설정 참고)",
     "Переключить язык UI (полный список и Авто — в настройках)"},
    {"Paused (F11)", "已暫停 (F11)", "一時停止中 (F11)", "일시정지됨 (F11)", "Пауза (F11)"},
    {"SPF Panel", "SPF 面板", "SPF パネル", "SPF 패널", "Панель SPF"},
    {"Characters", "角色", "キャラ", "캐릭터", "Персонажи"},
    {"Hotkeys", "快速鍵", "ホットキー", "단축키", "Клавиши"},
    {"Settings", "設定", "設定", "설정", "Настройки"},
    {"Resume (F11)", "恢復 (F11)", "再開 (F11)", "재개 (F11)", "Продолжить (F11)"},
    {"Pause (F11)", "暫停 (F11)", "一時停止 (F11)", "일시정지 (F11)", "Пауза (F11)"},
    {"Reload (F10)", "重新載入 (F10)", "再読込 (F10)", "새로고침 (F10)", "Перезагр. (F10)"},
    {"SPF Paused (F11 to resume)  ·  Drag header to move  ·  Drag // to resize",
     "SPF 已暫停 (按 F11 恢復)  ·  拖曳頂欄移動  ·  右下角調整大小",
     "SPF 一時停止中 (F11 で再開)  ·  上部ドラッグで移動  ·  右下 // でサイズ変更",
     "SPF 일시정지됨 (F11로 재개)  ·  상단 드래그로 이동  ·  우하단 // 로 크기 조절",
     "SPF на паузе (F11 — продолжить)  ·  Перетащите шапку  ·  // — размер"},
    {"Drag header to move  ·  +/- Zoom  ·  Drag // to resize",
     "拖曳頂欄移動  ·  +/- 縮放  ·  右下角調整大小",
     "上部ドラッグで移動  ·  +/- 拡大縮小  ·  右下 // でサイズ変更",
     "상단 드래그로 이동  ·  +/- 확대/축소  ·  우하단 // 로 크기 조절",
     "Перетащите шапку  ·  +/- Масштаб  ·  // — размер"},
    {"No global logic mods found under _SPF\\logic\\.",
     "尚無全域規則 Mod。請將獨立 mod.ini 放入 _SPF\\logic\\ 目錄。",
     "_SPF\\logic\\ 内に全体ロジック Mod が見つかりません。",
     "_SPF\\logic\\ 폴더에서 전역 로직 Mod를 찾지 못했습니다.",
     "В папке _SPF\\logic\\ не найдено общих логических модов."},
    {"Active Characters: %d", "在場驅動角色: %d 個", "稼働キャラ: %d", "활성 캐릭터: %d명", "Активные перс.: %d"},
    {"Native Physics Nodes: %d", "原生物理節點: %d 個", "物理ノード: %d", "네이티브 물리 노드: %d개", "Узлы физики: %d"},
    {"Character Mods", "角色 Mod", "キャラ Mod", "캐릭터 Mod", "Моды перс."},
    {"Sync", "重新整理", "更新", "새로고침", "Обновить"},
    {"Live*", "僅在場*", "表示中*", "현재만*", "В сцене*"},
    {"Live", "僅在場", "表示中", "현재만", "В сцене"},
    {"Search mods...", "搜尋角色 / Mod...", "キャラ / Mod を検索...", "캐릭터 / Mod 검색...", "Поиск модов..."},
    {"No active character mods in the current scene.",
     "目前場景尚無在場角色 Mod。",
     "現在のシーンに有効なキャラ Mod がありません。",
     "현재 씬에 활성화된 캐릭터 Mod가 없습니다.",
     "В текущей сцене нет активных модов персонажей."},
    {"No character mods found in detected mod directories.",
     "Mod 目錄下暫未發現角色 Mod。",
     "検出された Mod フォルダ内にキャラ Mod が見つかりません。",
     "감지된 Mod 폴더에서 캐릭터 Mod를 찾지 못했습니다.",
     "В обнаруженных папках модов не найдены моды персонажей."},
    {"  Player×%d  NPC×%d  UI×%d", "  主控×%d  NPC×%d  預覽×%d", "  自機×%d  NPC×%d  UI×%d", "  플레이어×%d  NPC×%d  UI×%d", "  Игрок×%d  NPC×%d  UI×%d"},
    {"  Global Logic Rule · v%s", "  全域邏輯規則 · v%s", "  全体ロジックルール · v%s", "  전역 로직 규칙 · v%s", "  Общее правило · v%s"},
    {"Reset", "重設", "リセット", "초기화", "Сброс"},
    {"Open Custom UI", "開啟自訂介面", "カスタム UI を開く", "커스텀 UI 열기", "Открыть свой UI"},
    {"Interact: ON", "互動: 開", "インタラクト: ON", "상호작용: 켜짐", "Взаимод.: ВКЛ"},
    {"Interact: OFF", "互動: 關", "インタラクト: OFF", "상호작용: 꺼짐", "Взаимод.: ВЫКЛ"},
    {"3D mouse interaction zones enabled (click to disable)",
     "已啟用此 Mod 的 3D 滑鼠互動熱區（點擊關閉）",
     "この Mod の 3D マウス操作エリアが有効です（クリックで無効化）",
     "이 Mod의 3D 마우스 상호작용 영역이 켜져 있습니다 (클릭하여 끄기)",
     "Зоны 3D-взаимодействия включены (нажмите для отключения)"},
    {"3D mouse interaction zones disabled (zero overhead, click to enable)",
     "已關閉此 Mod 的 3D 滑鼠互動熱區（零命中開銷，點擊開啟）",
     "3D マウス操作エリアは無効です（負荷ゼロ、クリックで有効化）",
     "3D 마우스 상호작용 영역이 꺼져 있습니다 (부하 0, 클릭하여 켜기)",
     "Зоны 3D-взаимодействия отключены (0 нагрузки, нажмите для включения)"},
    {"Last Error: %s", "最近錯誤: %s", "最新エラー: %s", "최근 오류: %s", "Последняя ошибка: %s"},
    {"Appearance", "外觀", "外観", "외형", "Внешность"},
    {"Materials", "材質槽", "マテリアル", "머티리얼", "Материалы"},
    {"Parameters", "參數", "パラメータ", "파라미터", "Параметры"},
    {"Animations", "動畫", "アニメ", "애니메이션", "Анимации"},
    {"Outfit & Part Toggles", "服裝與部件開關", "衣装・パーツ切替", "의상 및 파츠 토글", "Переключатели одежды"},
    {"Rebind Hotkey...", "修改快速鍵...", "キーを変更...", "단축키 변경...", "Переназначить..."},
    {"Morph Target Sliders", "形態鍵滑桿", "モーフスライダー", "모프 타겟 슬라이더", "Слайдеры морфов"},
    {"Configured: %.3f  |  Effective: %.3f", "設定值: %.3f  |  生效值: %.3f", "設定値: %.3f  |  適用値: %.3f", "설정값: %.3f  |  적용값: %.3f", "Задано: %.3f  |  Активно: %.3f"},
    {"Morph Channel: %s  |  Range: [%.2f, %.2f]", "形態鍵通道: %s  |  範圍: [%.2f, %.2f]", "モーフ: %s  |  範囲: [%.2f, %.2f]", "모프 채널: %s  |  범위: [%.2f, %.2f]", "Канал морфа: %s  |  Диапазон: [%.2f, %.2f]"},
    {"Original: %s", "原文: %s", "原文: %s", "원문: %s", "Оригинал: %s"},
    {"Custom Animations", "自訂動畫", "カスタムアニメ", "커스텀 애니메이션", "Кастомные анимации"},
    {"%s  [Curves×%zu%s · %s]", "%s  [曲線×%zu%s · %s]", "%s  [カーブ×%zu%s · %s]", "%s  [커브×%zu%s · %s]", "%s  [Кривые×%zu%s · %s]"},
    {" · Loop", " · 循環", " · ループ", " · 반복", " · Цикл"},
    {"Playing", "播放中", "再生中", "재생 중", "Играет"},
    {"Stopped", "已停止", "停止中", "정지됨", "Остановлено"},
    {"Stop", "停止", "停止", "정지", "Стоп"},
    {"Play", "播放", "再生", "재생", "Пуск"},
    {"Parameters & Presets", "參數與預設", "パラメータ & プリセット", "파라미터 및 프리셋", "Параметры и пресеты"},
    {"Enabled", "已啟用", "有効", "켜짐", "Вкл."},
    {"Disabled", "已關閉", "無効", "꺼짐", "Выкл."},
    {"Source: Overridden by animation curve (drag to take control)",
     "驅動源: 動畫通道覆蓋中 (拖曳可接管)",
     "制御元: アニメカーブで上書き中（ドラッグで手動操作）",
     "구동원: 애니메이션 커브가 제어 중 (드래그하여 수동 제어)",
     "Источник: кривая анимации (перетащите для ручного управления)"},
    {"Derived", "派生", "派生", "파생", "Вычисляемый"},
    {"Physics", "物理", "物理", "물리", "Физика"},
    {"Attachments", "掛件", "アタッチメント", "장착물", "Объекты"},
    {"Interact", "互動", "操作", "상호작용", "Интерактив"},
    {"▾ Hide Bindings & Rules (", "▾ 收合綁定與規則詳情 (", "▾ バインドとルールの詳細を隠す (", "▾ 바인딩 및 규칙 상세 접기 (", "▾ Скрыть привязки и правила ("},
    {"▸ Bindings & Rules (", "▸ 綁定與規則詳情 (", "▸ バインドとルールの詳細 (", "▸ 바인딩 및 규칙 상세 (", "▸ Привязки и правила ("},
    {"AnimChain Active", "AnimChain 啟用中", "AnimChain 有効", "AnimChain 활성", "AnimChain активен"},
    {"Paused by Condition", "條件暫停", "条件により一時停止", "조건에 의해 일시정지", "Пауза по условию"},
    {"Native Physics Profile: ", "原生物理設定: ", "ネイティブ物理プロファイル: ", "네이티브 물리 프로필: ", "Профиль физики: "},
    {"3D Interact Zone: %s  (Bone %s · Radius %.1f)", "3D 互動熱區: %s  (骨骼 %s · 半徑 %.1f)", "3D 操作エリア: %s  (ボーン %s · 半径 %.1f)", "3D 상호작용 영역: %s  (본 %s · 반경 %.1f)", "3D-зона: %s  (Кость %s · Радиус %.1f)"},
    {"Bone: ", "掛點: ", "ボーン: ", "본: ", "Кость: "},
    {"Visible", "顯示中", "表示中", "표시 중", "Видимо"},
    {"Hidden", "已隱藏", "非表示", "숨김", "Скрыто"},
    {"Material Override: %s (%s · Scalar×%zu Vector×%zu Tex×%zu%s%s)",
     "材質覆寫: %s (%s · 純量×%zu 向量×%zu 貼圖×%zu%s%s)",
     "マテリアル上書き: %s (%s · スカラー×%zu ベクトル×%zu テクスチャ×%zu%s%s)",
     "머티리얼 덮어쓰기: %s (%s · 스칼라×%zu 벡터×%zu 텍스처×%zu%s%s)",
     "Переопред. материала: %s (%s · Скаляр×%zu Вектор×%zu Текст.×%zu%s%s)"},
    {"All Matching Slots", "全部符合槽", "一致する全スロット", "일치하는 모든 슬롯", "Все подх. слоты"},
    {" · Opacity", " · 透明度", " · 透明度", " · 투명도", " · Прозрачн."},
    {" · Swap Mat", " · 換材質", " · 材質置換", " · 머티리얼 교체", " · Замена мат."},
    {"Global Scope", "全域生效", "全体適用", "전역 적용", "Глобально"},
    {"Character Scope", "角色生效", "キャラ適用", "캐릭터 적용", "Персонаж"},
    {"Live Physics Status", "即時物理狀態", "リアルタイム物理ステータス", "실시간 물리 상태", "Состояние физики"},
    {"No active scene skeletons match this physics rule.",
     "目前場景沒有符合此物理規則的骨骼。",
     "この物理ルールに一致するスケルトンがシーン内にありません。",
     "현재 씬에 이 물리 규칙과 일치하는 스켈레톤이 없습니다.",
     "В сцене нет скелетов, подходящих под это правило физики."},
    {"%s [%s]  ·  Bones: %s", "%s [%s]  ·  骨骼: %s", "%s [%s]  ·  ボーン: %s", "%s [%s]  ·  본: %s", "%s [%s]  ·  Кости: %s"},
    {"CDO Unlocked · %d Nodes", "已解鎖 CDO · %d 節點", "CDO 解除済 · %d ノード", "CDO 잠금해제 · %d 노드", "CDO разбл. · %d узл."},
    {"Kawaii ×%d Active", "Kawaii ×%d 生效", "Kawaii ×%d 稼働中", "Kawaii ×%d 활성", "Kawaii ×%d актив."},
    {"No Matching Physics Nodes", "無符合的物理節點", "一致する物理ノードなし", "일치하는 물리 노드 없음", "Нет узлов физики"},
    {"Select an active character mod on the left, or click 'Refresh' to read its live material slots.",
     "請在左側選擇已載入的在場角色 Mod，或點擊「重新整理」讀取其實時材質槽。",
     "左側からシーン内のキャラ Mod を選択するか、「更新」でライブスロットを読み込んでください。",
     "왼쪽에서 활성 캐릭터 Mod를 선택하거나 '새로고침'을 눌러 머티리얼 슬롯을 불러오세요.",
     "Выберите активный мод персонажа слева или нажмите «Обновить» для чтения слотов."},
    {"%s · %zu Slots", "%s · %zu 槽", "%s · %zu スロット", "%s · %zu 슬롯", "%s · %zu слот."},
    {"Save Preset", "存為預設", "プリセット保存", "프리셋 저장", "Сохр. пресет"},
    {"Update INI", "更新儲存", "設定を更新", "설정 업데이트", "Обновить INI"},
    {"Save Config", "儲存設定", "設定を保存", "설정 저장", "Сохранить"},
    {"Restore All", "全部還原", "すべて復元", "모두 복원", "Сбросить всё"},
    {"Edited*", "僅已改*", "変更済*", "수정됨*", "Измен.*"},
    {"Edited", "僅已改", "変更済", "수정됨", "Измен."},
    {"Filter slots...", "搜尋槽名...", "スロット検索...", "슬롯 검색...", "Фильтр слотов..."},
    {"Presets:", "預設:", "プリセット:", "프리셋:", "Пресеты:"},
    {"Press key...", "請按鍵...", "キー入力...", "키 입력...", "Нажмите..."},
    {"Cycle Key:", "切換鍵:", "切替キー:", "전환 키:", "Клавиша:"},
    {"None", "無", "なし", "없음", "Нет"},
    {"Show", "顯示", "表示", "표시", "Показ"},
    {"Hide", "隱藏", "非表示", "숨김", "Скрыть"},
    {"Params", "參數", "詳細", "속성", "Парам."},
    {"Material: %s (%s)", "材質: %s (%s)", "マテリアル: %s (%s)", "머티리얼: %s (%s)", "Материал: %s (%s)"},
    {"Mode: Translucent Swap", "模式: 真半透材質", "方式: 半透明置換", "모드: 반투명 교체", "Режим: Полупрозрачный"},
    {"Mode: Native Param", "模式: 原材質參數", "方式: 原材質パラメータ", "모드: 원본 파라미터", "Режим: Родной парам."},
    {"▾ Hide Advanced (Custom Hotkey Slot Groups / Shader Params)",
     "▾ 收合進階設定 (自訂快速鍵槽位組 / 底層參數)",
     "▾ 詳細設定を隠す (カスタムキーグループ / シェーダーパラメータ)",
     "▾ 고급 설정 접기 (커스텀 단축키 슬롯 그룹 / 셰이더 파라미터)",
     "▾ Скрыть расширенные (группы слотов / параметры шейдера)"},
    {"▸ Advanced (Custom Hotkey Slot Groups / Shader Params)",
     "▸ 進階設定 (自訂快速鍵槽位組 / 底層參數)",
     "▸ 詳細設定 (カスタムキーグループ / シェーダーパラメータ)",
     "▸ 고급 설정 (커스텀 단축키 슬롯 그룹 / 셰이더 파라미터)",
     "▸ Расширенные (группы слотов / параметры шейдера)"},
    {"Sync All Matching Meshes: ON", "同步全部同名實例: ON", "同名メッシュ全同期: ON", "동일 메시 전체 동기화: ON", "Синхр. все меши: ВКЛ"},
    {"Current Instance Only", "僅修改目前實例", "現在のインスタンスのみ", "현재 인스턴스만", "Только текущий"},
    {"Delete Saved Config", "刪除已儲存設定", "保存済設定を削除", "저장된 설정 삭제", "Удалить конфиг"},
    {"Custom Hotkey Slot Groups (check slots above, then click Save Config):",
     "自訂槽位快速鍵組 (先勾選上方槽位，儲存設定後生效):",
     "カスタムキー・スロットグループ（上でスロットにチェックを入れ、設定を保存してください）:",
     "커스텀 단축키 슬롯 그룹 (위에서 슬롯 선택 후 '설정 저장' 클릭):",
     "Группы слотов на клавиши (отметьте слоты выше и нажмите «Сохранить»):"},
    {"Group name (e.g. Coat)", "組名(如 外套)", "グループ名 (例: コート)", "그룹명 (예: 코트)", "Имя группы (напр. Пальто)"},
    {"Opacity Toggle", "半透切換", "透明度切替", "투명도 전환", "Прозрачность"},
    {"Visibility", "顯隱切換", "表示切替", "표시 전환", "Видимость"},
    {"Key:", "鍵:", "キー:", "키:", "Клавиша:"},
    {"Record", "錄鍵", "入力", "녹화", "Запись"},
    {"+ Add", "+ 新增", "+ 追加", "+ 추가", "+ Доб."},
    {"Target Opacity##GrpOp", "目標透明度##GrpOp", "目標透明度##GrpOp", "목표 투명도##GrpOp", "Целевая прозр.##GrpOp"},
    {"• %s [Slots %s]", "• %s [槽 %s]", "• %s [スロット %s]", "• %s [슬롯 %s]", "• %s [Слоты %s]"},
    {"Del", "刪", "削除", "삭제", "Удал."},
    {"Mod Hotkeys", "本 Mod 快速鍵", "この Mod のホットキー", "Mod 단축키", "Клавиши мода"},
    {"Rebind", "改鍵", "変更", "변경", "Изм."},
    {"Unbound", "未綁定", "未設定", "미지정", "Не задано"},
    {"Hotkeys Overview", "快速鍵總覽", "ホットキー一覧", "단축키 전체 보기", "Обзор горячих клавиш"},
    {"Detected %zu conflict(s) with global reserved keys or duplicate bindings within a mod (shared keys across different mods are normal):",
     "偵測到 %zu 處與全域保留鍵或同 Mod 重複綁鍵（不同 Mod 共用鍵位屬正常，點擊右側「改鍵」可調整）:",
     "グローバル予約キーまたは同一 Mod 内の重複バインドが %zu 件あります（別 Mod 同士の共有は正常です）:",
     "전역 예약 키 또는 동일 Mod 내 중복 키가 %zu건 감지되었습니다 (서로 다른 Mod 간 키 공유는 정상입니다):",
     "Найдено %zu конфликт(ов) с глобальными клавишами или внутри мода (совпадение у разных модов — норма):"},
    {"  ... %zu more highlighted below or in diagnostics dump",
     "  ... 其餘 %zu 處請查看下方高亮列或匯出診斷快照",
     "  ... 他 %zu 件は下のハイライト行または診断ダンプを参照",
     "  ... 나머지 %zu건은 아래 강조 항목 또는 진단 덤프 참고",
     "  ... ещё %zu выделено ниже или в дампе диагностики"},
    {"  [Conflict: ", "  [衝突: ", "  [競合: ", "  [충돌: ", "  [Конфликт: "},
    {"No hotkeys bound by currently loaded mods.",
     "目前已載入的 Mod 暫無綁定快速鍵。",
     "現在読み込まれている Mod にはホットキーが設定されていません。",
     "현재 로드된 Mod에 지정된 단축키가 없습니다.",
     "У загруженных модов нет назначенных горячих клавиш."},

    // --- Reorganized Settings Tab (4 clean sections) ---
    {"Panel & Appearance", "外觀與面板", "外観とパネル", "외관 및 패널", "Внешний вид и панель"},
    {"UI Language", "介面語言", "表示言語", "인터페이스 언어", "Язык интерфейса"},
    {"Auto", "自動", "自動", "자동", "Авто"},
    {"Follow Windows display language automatically (built-in: ZH / ZH-TW / EN / JA / KO / RU).\nCustom packs in _SPF\\i18n\\ui.<lang>.ini are detected automatically.",
     "自動跟隨系統顯示語言（內建 简中 / 繁中 / EN / 日本語 / 한국어 / Русский）。\n將外部語言檔放入 _SPF\\i18n\\ui.<lang>.ini 即可零外掛自動擴充新語言。",
     "Windows の表示言語に自動追従します（内蔵: 简中 / 繁中 / EN / 日本語 / 한국어 / Русский）。\n_SPF\\i18n\\ui.<lang>.ini に言語ファイルを置くだけで拡張できます。",
     "Windows 표시 언어를 자동으로 따릅니다 (내장: 简中 / 繁中 / EN / 日本語 / 한국어 / Русский).\n_SPF\\i18n\\ui.<lang>.ini에 언어 파일을 추가해 확장할 수 있습니다.",
     "Автоопределение языка Windows (встроены: ZH / ZH-TW / EN / JA / KO / RU).\nДоп. языки подхватываются из _SPF\\i18n\\ui.<lang>.ini."},
    {"Auto-Translate Single-Language Mod Labels", "自動翻譯單語 Mod 標籤", "単言語 Mod ラベル自動翻訳", "단일 언어 Mod 라벨 자동 번역", "Автоперевод меток модов"},
    {"Original Only", "僅原文", "原文のみ", "원문만", "Оригинал"},
    {"Offline bidirectional glossary translates common outfit/part/morph/state names across all 6 languages with zero network traffic.\nUnrecognized proper names stay untouched. Extend terms in _SPF\\glossary.user.ini or add per-mod packs in _SPF\\i18n\\<mod_id>.<lang>.ini.",
     "離線雙向詞庫，零聯網自動互譯常見服裝、部件、形態鍵與狀態標籤（未完整匹配的專有名稱保留原文）。\n可在 _SPF\\glossary.user.ini 追加自訂詞條，或在 _SPF\\i18n\\<mod_id>.<lang>.ini 放置單 Mod 翻譯檔。",
     "完全オフラインの多言語辞書で、衣装・パーツ・モーフ・状態名を自動翻訳します（未一致の固有名詞は原文維持）。\n_SPF\\glossary.user.ini で語彙追加、_SPF\\i18n\\<mod_id>.<lang>.ini で Mod 別翻訳も利用可能です。",
     "완전 오프라인 양방향 사전으로 의상·파츠·모프·상태 라벨을 자동 번역합니다 (미일치 고유명사는 원문 유지).\n_SPF\\glossary.user.ini로 용어를 추가하거나 _SPF\\i18n\\<mod_id>.<lang>.ini로 개별 번역 팩을 적용할 수 있습니다.",
     "Офлайн-словарь автоматически переводит типовые названия одежды, частей и морфов без сети (имена собственные не искажаются).\nРасширение: _SPF\\glossary.user.ini или _SPF\\i18n\\<mod_id>.<lang>.ini."},
    {"Panel Theme", "面板主題", "パネルテーマ", "패널 테마", "Тема панели"},
    {"Dark Frosted", "深色磨砂", "ダークフロスト", "다크 프로스트", "Тёмное стекло"},
    {"Light Frosted", "淺色磨砂", "ライトフロスト", "라이트 프로스트", "Светлое стекло"},
    {"Panel Scale", "面板縮放", "パネル拡大率", "패널 배율", "Масштаб панели"},
    {"Panel Acrylic Opacity", "面板磨砂透明度", "パネル不透明度", "패널 아크릴 투명도", "Непрозрачность панели"},
    {"Entity Count Badges", "在場實體角標", "シーン内個体数バッジ", "씬 내 개체 수 배지", "Счётчики сущностей"},
    {"Shown", "顯示", "表示", "표시", "Показ."},
    {"Show live Player / NPC / UI preview counts next to the selected character mod name.",
     "在角色 Mod 標題旁顯示目前在場的主控 / NPC / 預覽實例數量。",
     "選択中のキャラ Mod 名の横に、自機 / NPC / UI プレビューの稼働数を表示します。",
     "선택한 캐릭터 Mod 이름 옆에 현재 씬의 플레이어 / NPC / UI 미리보기 개수를 표시합니다.",
     "Показывать число активных моделей (Игрок / NPC / UI) рядом с названием мода."},
    {"Header Quick Controls", "頂欄快捷按鈕", "上部クイックボタン", "상단 빠른 버튼", "Кнопки в шапке"},
    {"Show language, theme, and zoom quick buttons in the top header bar (hide for a cleaner minimal title bar).",
     "在頂欄顯示語言、主題與縮放快捷按鈕；關閉後頂欄更簡潔，相關選項仍可在設定中調整。",
     "上部バーに言語・テーマ・ズームボタンを表示します（オフでシンプルなタイトルバーになります）。",
     "상단 바에 언어·테마·배율 빠른 버튼을 표시합니다 (끄면 더 깔끔한 헤더를 사용합니다).",
     "Кнопки языка, темы и масштаба в шапке (отключите для минималистичного вида)."},
    {"Footer Hint Bar", "底部提示欄", "下部ヒントバー", "하단 안내 바", "Нижняя панель"},
    {"Show the bottom status & drag/resize hint bar (you can still resize from the bottom-right corner when hidden).",
     "顯示底部狀態與拖曳/縮放提示欄；隱藏後內容區更大，仍可拖曳右下角調整視窗大小。",
     "下部のステータス・操作ヒントバーを表示します（非表示でも右下角からリサイズ可能です）。",
     "하단 상태 및 드래그 안내 바를 표시합니다 (숨겨도 우측 하단 모서리에서 크기 조절 가능).",
     "Нижняя строка подсказок (при скрытии размер всё равно меняется за правый нижний угол)."},
    {"Active Characters Only", "角色欄僅顯示在場", "シーン内キャラのみ表示", "현재 씬 캐릭터만 표시", "Только в сцене"},
    {"Filter the Character Mods sidebar to show only characters currently present in the scene.",
     "角色 Mod 側欄預設只顯示目前場景中已出場的角色（與側欄「僅在場」按鈕同步）。",
     "キャラ Mod サイドバーに現在のシーン内にいるキャラのみを表示します。",
     "캐릭터 Mod 사이드바에 현재 씬에 등장 중인 캐릭터만 필터링해 표시합니다.",
     "Показывать в списке только персонажей, присутствующих в текущей сцене."},
    {"Built-in Features", "內建功能", "内蔵機能", "내장 기능", "Встроенные функции"},
    {"Disable Close-Camera & Proximity Fade", "鏡頭近距防虛化", "近距離カメラ透過を無効化", "근접 카메라 반투명 방지", "Анти-прозрачность камеры"},
    {"On by default: prevents close-camera fade on characters/NPCs/passersby and character-to-character proximity fade (zero per-frame polling, cleanly restores vanilla values when disabled).",
     "預設開啟：內建關閉主控角色近鏡頭虛化、NPC/路人貼近鏡頭虛化，以及角色互相靠太近時的虛化（零每幀輪詢，關閉後自動還原原版數值）。",
     "既定で有効：キャラ・NPC のカメラ近接透過やキャラ同士の接近透過を防止します（毎フレーム監視なし、無効時はバニラ値へ自動復元）。",
     "기본 켜짐: 캐릭터/NPC 근접 카메라 투명화 및 캐릭터 간 근접 투명화를 방지합니다 (프레임 폴링 없음, 끄면 원본 값 복원).",
     "Вкл. по умолчанию: убирает полупрозрачность персонажей и NPC вблизи камеры (0 опроса, при выключении возвращает исходные значения)."},
    {"Hide Game UID", "隱藏遊戲 UID", "ゲーム UID を非表示", "게임 UID 숨기기", "Скрыть игровой UID"},
    {"Hides visible in-game UID widgets (bottom HUD UID, Profile UID, Photo Mode Share UID) while preserving the network ping indicator.\nZero per-frame polling; cleanly restores original visibility when disabled; stays active during F11 pause.\nAdd custom rules in game_profile.user.ini under [HideUid] via widget.add.0=...",
     "隱藏畫面可見 UID（左下角常駐 UID、個人資料頁 UID、拍照分享 UID），保留網路延遲顯示。\n零每幀輪詢，關閉後無損恢復原版顯示；不受 F11 暫停影響，防止切回原版模型時外洩 UID。\n如需追加隱藏控件，可在 game_profile.user.ini 的 [HideUid] 中新增 widget.add.0=...。",
     "画面上の UID（左下常駐・プロフィール・撮影シェア）を隠し、Ping 表示は維持します。\n毎フレーム監視なし、オフで元に戻り、F11 一時停止中も保護を維持します。\ngame_profile.user.ini の [HideUid] に widget.add.0=... で追加可能です。",
     "화면에 표시되는 UID(좌하단 HUD, 프로필, 사진 공유)를 숨기며 네트워크 핑은 유지합니다.\n프레임 폴링 없음, 끄면 원상 복구되며 F11 일시정지 중에도 UID 노출을 막습니다.\ngame_profile.user.ini의 [HideUid]에서 widget.add.0=...로 규칙을 추가할 수 있습니다.",
     "Скрывает UID (HUD внизу, профиль, фоторежим), сохраняя пинг.\n0 опроса, чистое восстановление, остаётся активным на паузе F11.\nДоп. виджеты: game_profile.user.ini -> [HideUid] -> widget.add.0=..."},
    {"Apply Global Material Rules to Vanilla Characters", "全域材質規則對原版角色生效", "全体マテリアル規則をバニラキャラにも適用", "전역 머티리얼 규칙을 기본 캐릭터에도 적용", "Глоб. материалы и для ванильных перс."},
    {"All Chars", "全部角色", "全キャラ", "모든 캐릭터", "Все перс."},
    {"Mods Only", "僅Mod角色", "Modのみ", "Mod만", "Только моды"},
    {"Off by default: global material rules only affect managed SPF character mods (strict zero-overhead whitelist).\nWhen enabled: also applies to vanilla characters while skipping weapons, props, and VFX.",
     "預設關閉：全域材質規則僅作用於已裝 SPF 角色 Mod 的網格，保持嚴格正向白名單零額外開銷。\n開啟後：同步作用於所有原版無 Mod 角色與頭/髮網格（仍會自動略過武器、場景與特效）。",
     "既定でオフ：SPF キャラ Mod のみに適用し負荷ゼロを維持します。\nオンにするとバニラキャラにも適用されます（武器・背景・エフェクトは自動除外）。",
     "기본 꺼짐: SPF 캐릭터 Mod에만 적용하여 추가 부하를 없앱니다.\n켜면 바닐라 캐릭터에도 적용됩니다 (무기·배경·이펙트는 자동 제외).",
     "По умолчанию выкл.: правила действуют только на моды SPF (нулевая нагрузка).\nПри вкл. действует и на ванильных персонажей (оружие/VFX пропускаются)."},
    {"Sync Outfits in Team & Menu Previews", "編隊與選單預覽同步換裝", "編成・メニュー画面でも衣装を同期", "편성 및 메뉴 미리보기 의상 동기화", "Синхр. костюмов в меню и отряде"},
    {"Synced", "已同步", "同期中", "동기화됨", "Синхр."},
    {"World Only", "僅場景", "フィールドのみ", "월드만", "Только мир"},
    {"When enabled, character menus, party screens, and 3D UI previews mirror your active outfit & material states.",
     "開啟後，在角色選單、編隊與預覽介面中也會同步顯示目前的服裝開關與材質狀態。",
     "有効にすると、キャラ画面・編成・3D プレビューにも現在の衣装とマテリアル状態が反映されます。",
     "켜면 캐릭터 메뉴, 파티 편성, 3D UI 미리보기에도 현재 의상과 머티리얼 상태가 반영됩니다.",
     "Отображать текущие состояния костюмов и материалов в меню, отряде и 3D-превью."},
    {"Hotkeys & Hot-Reload", "快速鍵與熱重載", "ホットキーと自動再読込", "단축키 및 자동 새로고침", "Клавиши и автоперезагрузка"},
    {"Multi-Character Hotkey Policy", "多角色同場按鍵策略", "複数キャラ同時出現時のキー動作", "다중 캐릭터 동시 단축키 정책", "Приоритет клавиш (неск. перс.)"},
    {"All Active", "全部在場", "全員に適用", "모든 활성", "Все активные"},
    {"Player First", "僅主控優先", "操作キャラ優先", "플레이어 우선", "Приоритет игрока"},
    {"Controls what happens when multiple on-screen characters share the same hotkey:\n• All Active: triggers every active matching mod.\n• Player First: prioritizes the currently controlled player character in World.",
     "當畫面中同時存在多個共用同一快速鍵的角色時：\n• 全部在場：螢幕內全部符合角色同時響應。\n• 僅主控優先：僅優先觸發目前主控角色。",
     "画面内の複数キャラが同じキーを共有する場合の動作:\n• 全員に適用: 一致する全キャラで実行。\n• 操作キャラ優先: 現在操作中のプレイヤーキャラを優先。",
     "화면 내 여러 캐릭터가 같은 단축키를 공유할 때의 동작:\n• 모든 활성: 화면 내 일치하는 모든 캐릭터에 적용.\n• 플레이어 우선: 현재 조작 중인 플레이어 캐릭터만 우선 적용.",
     "Поведение, если несколько персонажей в сцене используют одну клавишу:\n• Все активные: сработает на всех.\n• Приоритет игрока: только на управляемом персонаже."},
    {"Auto Hot-Reload on File Change", "檔案改動自動熱重載", "ファイル変更時の自動リロード", "파일 변경 시 자동 새로고침", "Автоперезагрузка при изм. файлов"},
    {"Manual (F10)", "僅手動 F10", "手動のみ (F10)", "수동 (F10)", "Вручную (F10)"},
    {"Automatically watches all detected mod directories (AuroraMods / ~mods / Mods, etc.), _SPF\\logic, and spf.ini for edits and hot-reloads after a 300ms debounce.",
     "自動監聽全部已識別的 Mod 目錄（如 AuroraMods / ~mods / Mods）、_SPF\\logic 與 spf.ini 的檔案變更，300ms 防抖後自動熱重載；關閉後僅按 F10 手動重載。",
     "検出された全 Mod フォルダ（AuroraMods / ~mods / Mods 等）・_SPF\\logic・spf.ini の変更を監視し、300ms 後に自動リロードします（オフ時は F10 のみ）。",
     "감지된 모든 Mod 폴더(AuroraMods / ~mods / Mods 등), _SPF\\logic, spf.ini 변경을 감시하여 300ms 후 자동 리로드합니다 (끄면 F10 수동만 사용).",
     "Отслеживает изменения во всех обнаруженных папках модов (AuroraMods / ~mods / Mods и др.), _SPF\\logic и spf.ini с автоперезагрузкой через 300мс."},
    {"Detected Mod Dirs (%zu): %s", "已識別 Mod 目錄 (%zu): %s", "検出 Mod フォルダ (%zu): %s", "감지된 Mod 폴더 (%zu): %s", "Папки модов (%zu): %s"},
    {"No mod directories detected (configure extra_mods_dirs in spf.ini or SPF_MODS_DIR)",
     "未定位到 Mod 目錄（可在 spf.ini 設定 extra_mods_dirs 或環境變數 SPF_MODS_DIR）",
     "Mod フォルダが見つかりません（spf.ini の extra_mods_dirs または SPF_MODS_DIR を設定）",
     "Mod 폴더가 감지되지 않음 (spf.ini의 extra_mods_dirs 또는 SPF_MODS_DIR 설정)",
     "Папки модов не найдены (задайте extra_mods_dirs в spf.ini или SPF_MODS_DIR)"},
    {"Active scanned mod directories (auto-detects multi-manager folders & NTFS junctions/symlinks):",
     "目前掃描的 Mod 目錄（自動識別多管理器目錄，支援 NTFS 軟連結/目錄聯接）：",
     "現在スキャン中の Mod フォルダ（複数マネージャー・NTFS ジャンクション対応）:",
     "현재 스캔 중인 Mod 폴더 (다중 매니저 및 NTFS 정션/심볼릭 링크 지원):",
     "Сканируемые папки модов (поддержка разных менеджеров и NTFS-ссылок):"},
    {"Config & Data Dir (_SPF): %s", "設定與資料目錄 (_SPF): %s", "設定・データフォルダ (_SPF): %s", "설정 및 데이터 폴더 (_SPF): %s", "Папка данных (_SPF): %s"},
    {"Global Keys: Panel %s  ·  Reload %s  ·  Pause %s  ·  Force ASI %s",
     "全域鍵: 面板 %s  ·  重載 %s  ·  暫停 %s  ·  強制視窗 %s",
     "全体キー: パネル %s  ·  再読込 %s  ·  一時停止 %s  ·  強制表示 %s",
     "전역 키: 패널 %s  ·  새로고침 %s  ·  일시정지 %s  ·  강제 패널 %s",
     "Глоб. клавиши: Панель %s  ·  Перезагр. %s  ·  Пауза %s  ·  ASI %s"},
    {"Save Settings (spf.ini)", "儲存目前設定 (spf.ini)", "現在の設定を保存 (spf.ini)", "현재 설정 저장 (spf.ini)", "Сохранить настройки (spf.ini)"},
    {"Tools & Diagnostics", "擴充工具與診斷", "ツールと診断", "도구 및 진단", "Инструменты и диагностика"},
    {"▾ Hide Third-Party Pak Import", "▾ 收合第三方 Pak 匯入", "▾ 外部 Pak インポートを隠す", "▾ 외부 Pak 가져오기 접기", "▾ Скрыть импорт сторонних Pak"},
    {"▸ Third-Party Pak Import (Generate mod.ini for Pak-only Mods)",
     "▸ 第三方 Pak 匯入（為無 mod.ini 的角色 Pak 一鍵產生清單）",
     "▸ 外部 Pak インポート（mod.ini の無い Pak 用マニフェスト自動生成）",
     "▸ 외부 Pak 가져오기 (mod.ini 없는 Pak용 설정 자동 생성)",
     "▸ Импорт сторонних Pak (генерация mod.ini для Pak-модов)"},
    {"Third-Party Pak Import", "第三方 Pak 匯入", "外部 Pak インポート", "외부 Pak 가져오기", "Импорт сторонних Pak"},
    {"Generate a manifest for third-party character Paks without mod.ini, then configure visibility, opacity & hotkeys under Characters -> Materials.",
     "為無 mod.ini 的第三方角色 Pak 一鍵產生清單，匯入後即可在「角色 → 材質槽」設定顯隱、透明度與快速鍵。",
     "mod.ini の無い外部キャラ Pak 用にマニフェストを自動生成します。インポート後は「キャラ → マテリアル」で表示・透明度・キーを設定できます。",
     "mod.ini가 없는 외부 캐릭터 Pak용 설정을 자동 생성합니다. 가져온 뒤 '캐릭터 → 머티리얼'에서 표시·투명도·단축키를 설정하세요.",
     "Создаёт mod.ini для сторонних Pak-модов, после чего слоты, прозрачность и клавиши настраиваются в «Персонажи -> Материалы»."},
    {"Scan Third-Party Paks", "掃描第三方 Pak", "外部 Pak をスキャン", "외부 Pak 스캔", "Сканировать Pak"},
    {"Scanning third-party Paks in background...", "正在背景掃描第三方 Pak...", "外部 Pak をバックグラウンドでスキャン中...", "백그라운드에서 외부 Pak 스캔 중...", "Фоновое сканирование сторонних Pak..."},
    {"Import", "匯入", "インポート", "가져오기", "Импорт"},
    {"Unlock Phys*", "解鎖物理*", "物理解除*", "물리해제*", "Физ.*"},
    {"Unlock Phys", "解鎖物理", "物理解除", "물리해제", "Физика"},
    {"Detected PostProcess AnimBP (%s). Enable to emit [PhysicsLayer0] so physics also runs in cutscenes & party menus.",
     "偵測到後處理動畫藍圖 (%s)。勾選後將在匯入時產生 [PhysicsLayer0]，使該物理在劇情與編隊介面同樣生效。",
     "PostProcess AnimBP (%s) を検出しました。有効にすると [PhysicsLayer0] を生成し、ムービーや編成画面でも物理が動作します。",
     "PostProcess AnimBP(%s)가 감지되었습니다. 켜면 [PhysicsLayer0]을 생성해 컷신과 편성 화면에서도 물리가 작동합니다.",
     "Обнаружен PostProcess AnimBP (%s). Включите для создания [PhysicsLayer0], чтобы физика работала в катсценах и меню."},
    {"  ·  Meshes×", "  ·  網格×", "  ·  メッシュ×", "  ·  메시×", "  ·  Меши×"},
    {" · Physics×", " · 物理×", " · 物理×", " · 물리×", " · Физика×"},
    {"  [Shared Mesh: ", "  [共用網格: ", "  [共有メッシュ: ", "  [공유 메시: ", "  [Общий меш: "},
    {"Circuit Breaker Tripped: %s%s(game offsets may have changed; export diagnostics dump & check ue54_offsets.ini)",
     "熔斷保護已觸發: %s%s（遊戲版本偏移可能變化，請匯出診斷快照並檢查 ue54_offsets.ini）",
     "安全ブレーカー発動: %s%s（ゲーム更新でオフセットが変わった可能性があります。診断ダンプと ue54_offsets.ini を確認してください）",
     "안전 차단기 작동: %s%s(게임 업데이트로 오프셋이 변경되었을 수 있습니다. 진단 덤프와 ue54_offsets.ini를 확인하세요)",
     "Сработала защита: %s%s(возможно, изменились смещения игры; проверьте дамп диагностики и ue54_offsets.ini)"},
    {"[MorphCompat Tripped] ", "[MorphCompat 熔斷] ", "[MorphCompat 停止] ", "[MorphCompat 차단] ", "[MorphCompat откл.] "},
    {"[PhysicsBridge Tripped]", "[PhysicsBridge 熔斷]", "[PhysicsBridge 停止]", "[PhysicsBridge 차단]", "[PhysicsBridge откл.]"},
    {"Last Reload Diagnostics: %zu Error(s) / %zu Warning(s)",
     "最近一次載入診斷: %zu 項錯誤 / %zu 項警告",
     "最新リロード診断: エラー %zu 件 / 警告 %zu 件",
     "최근 리로드 진단: 오류 %zu건 / 경고 %zu건",
     "Диагностика загрузки: %zu ош. / %zu предупр."},
    {"▾ Hide Runtime Status & Diagnostics", "▾ 收合執行狀態與診斷", "▾ 稼働ステータスと診断を隠す", "▾ 실행 상태 및 진단 접기", "▾ Скрыть статус и диагностику"},
    {"▸ Runtime Status & Diagnostics (Perf / Icon Cache / Dump)",
     "▸ 執行狀態與診斷 (效能統計 / 圖示快取 / 匯出快照)",
     "▸ 稼働ステータスと診断 (性能 / アイコンキャッシュ / ダンプ)",
     "▸ 실행 상태 및 진단 (성능 / 아이콘 캐시 / 덤프)",
     "▸ Статус и диагностика (производительность / кэш / дамп)"},
    {"Mode: %s  |  Tracked Mod Meshes: %zu  |  GUObjectArray: %d",
     "執行模式: %s  |  已綁定 Mod 網格: %zu  |  GUObjectArray: %d",
     "モード: %s  |  監視 Mod メッシュ: %zu  |  GUObjectArray: %d",
     "모드: %s  |  추적 Mod 메시: %zu  |  GUObjectArray: %d",
     "Режим: %s  |  Отслеж. мешей: %zu  |  GUObjectArray: %d"},
    {"Native Lifecycle (Event-Driven)", "原生生命週期零輪詢 (Event-Driven)", "ネイティブイベント駆動", "네이티브 이벤트 기반", "Событийный режим (Native)"},
    {"Compat Fallback", "相容回退模式", "互換フォールバック", "호환 폴백 모드", "Режим совместимости"},
    {"Lifecycle Events: OnReg=%llu  OnUnreg=%llu  SetMesh=%llu  |  PE Hit/Skip: %llu / %llu",
     "生命週期事件: OnReg=%llu  OnUnreg=%llu  SetMesh=%llu  |  PE 命中/略過: %llu / %llu",
     "ライフサイクル: OnReg=%llu  OnUnreg=%llu  SetMesh=%llu  |  PE Hit/Skip: %llu / %llu",
     "라이프사이클: OnReg=%llu  OnUnreg=%llu  SetMesh=%llu  |  PE Hit/Skip: %llu / %llu",
     "События: OnReg=%llu  OnUnreg=%llu  SetMesh=%llu  |  PE Hit/Skip: %llu / %llu"},
    {"Lock-Free Skips: Non-Mod Hook=%llu (Whitelist=%s)  |  Unbound WndProc=%llu",
     "無鎖快速略過: 非 Mod 網格 Hook=%llu 次 (正向白名單=%s)  |  非快速鍵 WndProc=%llu 次",
     "高速スキップ: 非Mod Hook=%llu (ホワイトリスト=%s)  |  未割当 WndProc=%llu",
     "무잠금 스킵: 비Mod Hook=%llu (화이트리스트=%s)  |  미지정 WndProc=%llu",
     "Быстрые пропуски: не-мод Hook=%llu (Список=%s)  |  WndProc=%llu"},
    {"GameThread Event Time: Last %lluus  Avg %lluus  Max %lluus  (Events=%llu, HiFreq=%s)",
     "GameThread 事件耗時: 最近 %lluus  均值 %lluus  峰值 %lluus  (總事件 %llu 次, 高頻=%s)",
     "GameThread 処理時間: 直近 %lluus  平均 %lluus  最大 %lluus  (計 %llu 回, 高頻度=%s)",
     "GameThread 처리 시간: 최근 %lluus  평균 %lluus  최대 %lluus  (총 %llu회, 고빈도=%s)",
     "GameThread: посл. %lluus  сред. %lluus  макс. %lluus  (Событий=%llu, Выс.част.=%s)"},
    {"Hook Max Latency: Bind=%lluus  Ctx=%lluus  ShowDetour=%lluus  UFunc=%lluus",
     "鉤子單次峰值: Bind=%lluus  Ctx=%lluus  ShowDetour=%lluus  UFunc=%lluus",
     "フック最大遅延: Bind=%lluus  Ctx=%lluus  ShowDetour=%lluus  UFunc=%lluus",
     "훅 최대 지연: Bind=%lluus  Ctx=%lluus  ShowDetour=%lluus  UFunc=%lluus",
     "Макс. задержка хуков: Bind=%lluus  Ctx=%lluus  ShowDetour=%lluus  UFunc=%lluus"},
    {"External Icon Cache: %zu Cached  |  %zu GPU Uploaded  |  VRAM %.2f / %.0f MB (LRU)",
     "外部圖示快取: 快取 %zu 項  |  已上傳 GPU %zu 張  |  顯存 %.2f / %.0f MB (LRU)",
     "アイコンキャッシュ: %zu 件  |  GPU 済 %zu 枚  |  VRAM %.2f / %.0f MB (LRU)",
     "외부 아이콘 캐시: %zu개  |  GPU 업로드 %zu개  |  VRAM %.2f / %.0f MB (LRU)",
     "Кэш иконок: %zu  |  В GPU: %zu  |  VRAM %.2f / %.0f МБ (LRU)"},
    {"Export Diagnostics (diagnostics_dump.txt)", "匯出診斷快照 (diagnostics_dump.txt)", "診断ダンプを出力 (diagnostics_dump.txt)", "진단 덤프 내보내기 (diagnostics_dump.txt)", "Экспорт диагностики (diagnostics_dump.txt)"},
    {"Rebind Hotkey: %s", "修改快速鍵: %s", "ホットキー変更: %s", "단축키 변경: %s", "Переназначить клавишу: %s"},
    {"Press a key combo, Esc to cancel", "請按組合鍵，Esc 取消錄入", "キーを入力（Esc でキャンセル）", "키 조합 입력 (Esc로 취소)", "Нажмите клавишу (Esc — отмена)"},
    {"Record Key", "按鍵錄入", "キー入力", "키 녹화", "Записать"},
    {"Clear", "清空按鍵", "クリア", "지우기", "Очистить"},
    {"Key Name (e.g. NumPad1 / F7 / None)", "按鍵名 (如 NumPad1 / F7 / None)", "キー名 (例: NumPad1 / F7 / None)", "키 이름 (예: NumPad1 / F7 / None)", "Имя клавиши (напр. NumPad1 / F7 / None)"},
    {"Unrecognized key name; please record again.", "未識別此按鍵，請重新錄入。", "認識できないキー名です。再入力してください。", "인식할 수 없는 키 이름입니다. 다시 입력하세요.", "Неизвестная клавиша, запишите снова."},
    {"Save", "確認儲存", "保存", "저장", "Сохранить"},
    {"Cancel", "取消", "キャンセル", "취소", "Отмена"},

    // --- Entity source labels ---
    {"World", "世界", "ワールド", "월드", "Мир"},
    {"Cutscene", "劇情", "ムービー", "컷신", "Катсцена"},
    {"Unknown", "未知", "不明", "알 수 없음", "Неизв."},

    // --- Runtime status messages (spf_dll_main.cpp) ---
    {"Waiting for UE reflection...", "等待 UE 反射初始化...", "UE リフレクション初期化待機中...", "UE 리플렉션 초기화 대기 중...", "Ожидание рефлексии UE..."},
    {"No active skeletal meshes in scene", "目前場景暫無可檢查的骨骼網格", "シーン内に検査可能なメッシュがありません", "현재 씬에 검사 가능한 스켈레탈 메시가 없습니다", "В сцене нет скелетных мешей"},
    {"Failed to read material slots (component may be unloading)", "未能讀取該網格材質槽 (物件可能正在卸載)", "マテリアルスロットの読取に失敗（アンロード中の可能性）", "머티리얼 슬롯을 읽지 못했습니다 (언로드 중일 수 있음)", "Не удалось прочитать слоты (объект выгружается)"},
    {"No slot edits, presets, or slot groups to save", "目前尚未修改槽位顯隱/透明度，也未新增預設或槽位組，無需儲存", "保存対象の変更・プリセット・スロットグループがありません", "저장할 슬롯 변경, 프리셋 또는 슬롯 그룹이 없습니다", "Нет изменений слотов, пресетов или групп для сохранения"},
    {"Failed to save INI: ", "儲存 INI 失敗: ", "INI 保存に失敗: ", "INI 저장 실패: ", "Ошибка сохранения INI: "},
    {"Updated imported mod config: ", "已更新匯入 Mod 設定: ", "インポート済 Mod 設定を更新: ", "가져온 Mod 설정 업데이트됨: ", "Обновлён конфиг импорт. мода: "},
    {"Saved slot config: _SPF\\custom\\", "已儲存角色槽位設定: _SPF\\custom\\", "スロット設定を保存: _SPF\\custom\\", "슬롯 설정 저장됨: _SPF\\custom\\", "Конфиг сохранён: _SPF\\custom\\"},
    {"Cleared slot & preset edits on imported mod", "已清空匯入 Mod 的槽位/預設設定", "インポート済 Mod のスロット/プリセット編集をクリアしました", "가져온 Mod의 슬롯/프리셋 편집이 초기화되었습니다", "Правки слотов и пресетов импорт. мода очищены"},
    {"Removed custom slot config: ", "已移除自訂槽位設定: ", "カスタムスロット設定を削除: ", "커스텀 슬롯 설정 삭제됨: ", "Удалён конфиг слотов: "},
    {"No mod directories found", "未定位到任何 Mod 目錄", "Mod フォルダが見つかりません", "Mod 폴더를 찾지 못했습니다", "Папки модов не найдены"},
    {"No unimported third-party character Paks found (all have mod.ini or none present)",
     "未發現尚未匯入的第三方角色 Pak（均已有 mod.ini 或目前目錄無純 Pak）",
     "未インポートの外部キャラ Pak は見つかりませんでした",
     "가져오지 않은 외부 캐릭터 Pak이 없습니다",
     "Неимпортированные сторонние Pak не найдены"},
    {"Import failed: no character skeletal mesh found in this Pak",
     "匯入失敗：未能從該 Pak 中識別到角色骨骼網格",
     "インポート失敗：この Pak 内にキャラメッシュが見つかりません",
     "가져오기 실패: 이 Pak에서 캐릭터 메시를 찾지 못했습니다",
     "Ошибка импорта: скелетный меш персонажа не найден в Pak"},
    {"Failed to write mod.ini: ", "寫入 mod.ini 失敗: ", "mod.ini の書込に失敗: ", "mod.ini 쓰기 실패: ", "Ошибка записи mod.ini: "},
    {"Restored all material slots & visibility", "已整身還原材質與槽位顯隱", "全マテリアルスロットと表示を復元しました", "모든 머티리얼 슬롯과 표시 상태를 복원했습니다", "Все слоты материалов и видимость восстановлены"},
    {"Restored Slot ", "已還原 Slot ", "スロットを復元: ", "슬롯 복원됨: ", "Восстановлен слот "},
    {"Captured current visibility & opacity as preset (click Save Config to persist)",
     "已擷取目前槽位顯隱與透明度為預設 (點擊「儲存設定」持久化)",
     "現在の表示・透明度をプリセットに保存しました（「設定を保存」で永続化）",
     "현재 표시 및 투명도를 프리셋으로 저장했습니다 ('설정 저장'으로 영구 적용)",
     "Состояние сохранено как пресет (нажмите «Сохранить» для записи)"},
    {"Applied preset: ", "已套用預覽預設: ", "プリセットを適用: ", "프리셋 적용됨: ", "Применён пресет: "},
    {"Deleted preset (click Save Config to update file)", "已刪除預設 (點擊「儲存設定」更新檔案)", "プリセットを削除しました（「設定を保存」で反映）", "프리셋이 삭제되었습니다 ('설정 저장'으로 반영)", "Пресет удалён (нажмите «Сохранить» для обновления)"},
    {"Preset cycle hotkey set to: ", "預設循環快速鍵已設為: ", "プリセット切替キーを設定: ", "프리셋 전환 키 설정됨: ", "Клавиша пресетов: "},
    {"Added custom slot group (click Save Config to activate)", "已新增自訂槽位組 (點擊「儲存設定」後立即生效)", "スロットグループを追加しました（「設定を保存」で有効化）", "슬롯 그룹 추가됨 ('설정 저장' 후 적용)", "Группа слотов добавлена (нажмите «Сохранить»)"},
    {"Updated slot group hotkey (click Save Config to persist)", "已更新槽位組快速鍵 (點擊「儲存設定」持久生效)", "グループのキーを更新しました（「設定を保存」で反映）", "슬롯 그룹 단축키 업데이트됨 ('설정 저장'으로 반영)", "Клавиша группы обновлена (нажмите «Сохранить»)"},
    {"Removed slot group (click Save Config to update file)", "已移除槽位組 (點擊「儲存設定」更新檔案)", "スロットグループを削除しました（「設定を保存」で反映）", "슬롯 그룹이 삭제되었습니다 ('설정 저장'으로 반영)", "Группа слотов удалена (нажмите «Сохранить»)"},
    {"Loaded %zu live material slot(s)", "已讀取 %zu 個即時材質槽", "%zu 個のマテリアルスロットを読み込みました", "실시간 머티리얼 슬롯 %zu개 로드됨", "Загружено слотов материала: %zu"},
    {"Found %zu third-party character Pak(s)", "掃描到 %zu 個第三方角色 Pak", "%zu 件の外部キャラ Pak を検出しました", "외부 캐릭터 Pak %zu개 발견됨", "Найдено сторонних Pak: %zu"},
    {"Imported '%s' — configure visibility & hotkeys in Characters -> Materials",
     "已匯入「%s」並生效，請前往「角色 → 材質槽」設定顯隱與快速鍵",
     "「%s」をインポートしました。「キャラ → マテリアル」で設定してください",
     "'%s' 가져오기 완료 — '캐릭터 → 머티리얼'에서 표시와 단축키를 설정하세요",
     "Импортирован «%s» — настройте в «Персонажи -> Материалы»"},
};

const std::unordered_map<std::string_view, const UiTrRow*>& GetBuiltinUiMap() {
    static const auto kMap = []() {
        std::unordered_map<std::string_view, const UiTrRow*> m;
        m.reserve(sizeof(kBuiltinUiTable) / sizeof(kBuiltinUiTable[0]) * 2);
        for (const auto& row : kBuiltinUiTable) {
            m.emplace(std::string_view(row.en), &row);
        }
        return m;
    }();
    return kMap;
}

// ============================================================================
// 3. Embedded 6-Language Bidirectional Mod Glossary (Plan A — 100% Offline)
//    Format: each column supports pipe-separated aliases; first token is canonical output!
// ============================================================================

struct GlossaryConceptRow {
    const char* zh;
    const char* zh_tw;
    const char* en;
    const char* ja;
    const char* ko;
    const char* ru;
};

constexpr GlossaryConceptRow kBuiltinGlossary[] = {
    // --- Outerwear & Tops ---
    {"外套|上衣外套|大外套|外衣|夹克", "外套|夾克|外衣", "Coat|Jacket|Outerwear|Outer", "コート|ジャケット|上着", "코트|재킷|외투", "Пальто|Куртка|Верхняя одежда"},
    {"披风|斗篷|大披风", "披風|斗篷", "Cloak|Cape|Mantle", "マント|ケープ|クローク", "망토|케이프", "Плащ|Накидка"},
    {"大衣|风衣", "大衣|風衣", "Overcoat|Trench Coat", "オーバーコート|トレンチコート", "오버코트|트렌치코트", "Плащ-пальто|Тренч"},
    {"礼服|连衣裙|长礼服|裙装", "禮服|連衣裙|長禮服", "Dress|Gown|Formal Dress", "ドレス|ワンピース", "드레스|원피스", "Платье"},
    {"上衣|衣身|主体上衣", "上衣", "Top|Upper|Shirt Top", "トップス|上衣", "상의", "Верх"},
    {"衬衫|衬衣|白衬衫", "襯衫|襯衣", "Shirt|Blouse", "シャツ|ブラウス", "셔츠|블라우스", "Рубашка|Блузка"},
    {"胸衣|抹胸|文胸|内衣上装|胸罩", "胸衣|抹胸|文胸|內衣上裝", "Bra|Bralette|Corset|Bustier", "ブラ|ビスチェ|コルセット", "브라|코르셋|뷔스티에", "Бюстгальтер|Корсет"},
    {"内衣|贴身衣物", "內衣|貼身衣物", "Underwear|Lingerie", "下着|ランジェリー", "속옷|란제리", "Нижнее бельё"},
    {"泳装|泳衣|比基尼", "泳裝|泳衣|比基尼", "Swimsuit|Bikini", "水着|ビキニ", "수영복|비키니", "Купальник|Бикини"},
    {"铠甲|护甲|盔甲|胸甲|肩甲", "鎧甲|護甲|盔甲|胸甲", "Armor|Chestplate|Pauldron", "鎧|アーマー|防具", "갑옷|아머", "Броня|Доспех"},
    {"袖子|袖套|长袖|衣袖", "袖子|袖套|長袖", "Sleeves|Sleeve", "袖|スリーブ", "소매|슬리브", "Рукава"},
    {"围巾|领巾|围脖", "圍巾|領巾", "Scarf|Neck Scarf", "マフラー|スカーフ", "스카프|목도리", "Шарф"},
    {"蝴蝶结|领结|丝带", "蝴蝶結|領結|絲帶", "Ribbon|Bow|Bowtie", "リボン|蝶ネクタイ", "리본|나비넥타이", "Бант|Лента"},
    {"领带", "領帶", "Tie|Necktie", "ネクタイ", "넥타이", "Галстук"},
    {"项圈|项链|颈饰|颈环", "項圈|項鍊|頸飾", "Choker|Necklace|Collar", "チョーカー|ネックレス", "초커|목걸이", "Чокер|Ожерелье"},
    {"披肩|肩披", "披肩", "Shawl|Shoulder Wrap", "ショール|肩掛け", "숄", "Шаль"},
    {"马甲|背心", "馬甲|背心", "Vest|Waistcoat", "ベスト|チョッキ", "조끼|베스트", "Жилет"},
    {"旗袍", "旗袍", "Cheongsam|Qipao", "チャイナドレス", "치파오", "Ципао"},
    {"女仆装|女仆", "女僕裝|女僕", "Maid Outfit|Maid", "メイド服|メイド", "메이드복|메이드", "Костюм горничной"},
    {"制服|校服", "制服|校服", "Uniform|School Uniform", "制服", "교복|제복", "Униформа|Форма"},
    {"和服", "和服", "Kimono", "着物|和服", "기모노", "Кимоно"},
    {"拉链|扣子|纽扣", "拉鍊|扣子|鈕扣", "Zipper|Buttons", "ファスナー|ボタン", "지퍼|단추", "Молния|Пуговицы"},

    // --- Bottoms, Legs & Footwear ---
    {"裙子|半身裙|下裙", "裙子|半身裙", "Skirt", "スカート", "스커트|치마", "Юбка"},
    {"短裙|迷你裙", "短裙|迷你裙", "Short Skirt|Miniskirt", "ミニスカート|短スカート", "미니스커트|짧은 치마", "Мини-юбка"},
    {"长裙", "長裙", "Long Skirt", "ロングスカート", "롱스커트|긴 치마", "Длинная юбка"},
    {"裙摆|后摆|衣摆|下摆", "裙襬|後襬|衣襬|下襬", "Skirt Hem|Hem|Train", "スカートの裾|裾", "치맛단|밑단", "Подол|Шлейф"},
    {"衬裙|裙撑|内裙", "襯裙|裙撐|內裙", "Petticoat|Undershirt|Inner Skirt", "ペチコート|アンダースカート", "페티코트|속치마", "Нижняя юбка"},
    {"裤子|长裤", "褲子|長褲", "Pants|Trousers", "パンツ|ズボン", "바지|팬츠", "Брюки|Штаны"},
    {"短裤|热裤|安全裤", "短褲|熱褲|安全褲", "Shorts|Hot Pants|Spats", "ショートパンツ|短パン|スパッツ", "반바지|핫팬츠|속바지", "Шорты"},
    {"内裤|胖次|底裤", "內褲|胖次|底褲", "Panties|Briefs", "パンツ|ショーツ", "팬티", "Трусики"},
    {"丝袜|长筒袜|过膝袜|连裤袜|袜子", "絲襪|長筒襪|過膝襪|連褲襪|襪子", "Stockings|Tights|Pantyhose|Thigh-Highs|Socks", "ストッキング|タイツ|ニーソックス|靴下", "스타킹|타이츠|니삭스|양말", "Чулки|Колготки|Носки"},
    {"黑丝|黑色丝袜", "黑絲|黑色絲襪", "Black Stockings|Black Tights", "黒ストッキング|黒タイツ", "검은 스타킹|흑스타킹", "Чёрные чулки"},
    {"白丝|白色丝袜", "白絲|白色絲襪", "White Stockings|White Tights", "白ストッキング|白タイツ", "흰 스타킹|백스타킹", "Белые чулки"},
    {"渔网袜|网袜", "漁網襪|網襪", "Fishnets|Fishnet Stockings", "網タイツ", "망사 스타킹", "Чулки в сетку"},
    {"吊袜带|袜带", "吊襪帶|襪帶", "Garter Belt|Garters", "ガーターベルト", "가터벨트", "Пояс для чулок"},
    {"腿环|腿饰|大腿环", "腿環|腿飾", "Leg Ring|Thigh Strap|Leg Band", "太ももリング|レッグリング", "허벅지 링|다리 장식", "Кольцо на бедро"},
    {"鞋子|鞋", "鞋子|鞋", "Shoes|Footwear", "靴|シューズ", "신발|구두", "Обувь|Туфли"},
    {"靴子|长靴|短靴", "靴子|長靴|短靴", "Boots|Long Boots", "ブーツ|ロングブーツ", "부츠|롱부츠", "Сапоги|Ботинки"},
    {"高跟鞋|高跟", "高跟鞋|高跟", "High Heels|Heels", "ハイヒール|ヒール", "하이힐|힐", "Каблуки|Туфли на каблуке"},
    {"光脚|赤脚|裸足", "光腳|赤腳|裸足", "Barefoot", "裸足", "맨발", "Босиком"},
    {"光腿|裸腿", "光腿|裸腿", "Bare Legs", "素足|生脚", "맨다리", "Голые ноги"},

    // --- Head, Hair & Accessories ---
    {"头发|发型|秀发", "頭髮|髮型", "Hair|Hairstyle", "髪|ヘアスタイル", "머리카락|헤어스타일", "Волосы|Причёска"},
    {"长发", "長髮", "Long Hair", "ロングヘア", "긴 머리", "Длинные волосы"},
    {"短发", "短髮", "Short Hair", "ショートヘア", "단발|짧은 머리", "Короткие волосы"},
    {"双马尾", "雙馬尾", "Twin-Tails|Twintails|Pigtails", "ツインテール", "트윈테일", "Два хвоста"},
    {"马尾", "馬尾", "Ponytail", "ポニーテール", "포니테일", "Конский хвост"},
    {"刘海", "瀏海", "Bangs|Fringe", "前髪", "앞머리", "Чёлка"},
    {"帽子|礼帽|贝雷帽|帽", "帽子|禮帽|貝雷帽", "Hat|Top Hat|Beret|Cap", "帽子|ハット|ベレー帽", "모자|베레모", "Шляпа|Берет"},
    {"头纱|面纱", "頭紗|面紗", "Veil", "ベール", "베일|면사포", "Вуаль|Фата"},
    {"发饰|发卡|头饰|发夹|发带|皇冠", "髮飾|髮夾|頭飾|髮帶|皇冠", "Hairpin|Hair Accessory|Headpiece|Headband|Crown", "髪飾り|ヘアピン|ヘッドドレス|王冠", "머리장식|헤어핀|왕관", "Заколка|Украшение для волос|Корона"},
    {"耳饰|耳环|耳坠", "耳飾|耳環|耳墜", "Earrings", "イヤリング|ピアス", "귀걸이", "Серьги"},
    {"眼镜|墨镜|眼罩", "眼鏡|墨鏡|眼罩", "Glasses|Sunglasses|Eyepatch", "眼鏡|サングラス|眼帯", "안경|선글라스|안대", "Очки|Повязка на глаз"},
    {"面具|口罩|面罩", "面具|口罩|面罩", "Mask", "マスク|仮面", "마스크|가면", "Маска"},
    {"翅膀|羽翼", "翅膀|羽翼", "Wings", "翼|ウィング", "날개", "Крылья"},
    {"尾巴", "尾巴", "Tail", "尻尾|テール", "꼬리", "Хвост"},
    {"猫耳|兽耳|兔耳|狐耳|耳朵", "貓耳|獸耳|兔耳|狐耳|耳朵", "Cat Ears|Animal Ears|Bunny Ears|Fox Ears|Ears", "猫耳|獣耳|うさ耳|狐耳|耳", "고양이 귀|동물 귀|토끼 귀|귀", "Кошачьи ушки|Ушки"},
    {"手套|袖饰|护腕|手环|手链", "手套|袖飾|護腕|手環", "Gloves|Cuffs|Wristbands|Bracelet", "手袋|グローブ|リストバンド", "장갑|글러브|팔찌", "Перчатки|Браслеты"},
    {"腰带|腰饰|腰封|束腰", "腰帶|腰飾|腰封", "Belt|Waist Accessory|Sash", "ベルト|腰飾り", "벨트|허리 장식", "Пояс|Ремень"},
    {"配饰|饰品|挂件|装饰|配件|小物件", "配飾|飾品|掛件|裝飾|配件", "Accessories|Accessory|Attachment|Ornament|Parts", "アクセサリー|装飾|パーツ", "액세서리|장식|파츠", "Аксессуары|Украшения|Детали"},
    {"背包|包包|挎包", "背包|包包|挎包", "Bag|Backpack|Pouch", "バッグ|リュック|ポーチ", "가방|백팩", "Сумка|Рюкзак"},
    {"武器|剑|刀|枪|法杖|伞", "武器|劍|刀|槍|法杖|傘", "Weapon|Sword|Gun|Staff|Umbrella", "武器|剣|銃|杖|傘", "무기|검|총|지팡이|우산", "Оружие|Меч|Посох|Зонт"},
    {"花瓣|花朵|玫瑰|蔷薇|蝴蝶", "花瓣|花朵|玫瑰|薔薇|蝴蝶", "Petals|Flower|Rose|Butterfly", "花びら|花|バラ|蝶", "꽃잎|꽃|장미|나비", "Лепестки|Цветок|Роза|Бабочка"},

    // --- Outfit & Toggle States ---
    {"服装状态切换|服装切换|服装开关|换装切换|换装", "服裝狀態切換|服裝切換|服裝開關|換裝", "Outfit Toggle|Outfit Switch|Costume Toggle", "衣装切替|衣装トグル", "의상 전환|의상 토글", "Переключение одежды"},
    {"服装状态|服装|服饰|套装|造型|款式", "服裝狀態|服裝|套裝|造型|款式", "Outfit|Costume|Style|Set", "衣装|コスチューム|スタイル", "의상|코스튬|스타일", "Костюм|Одежда|Стиль"},
    {"外观预设|预设列表", "外觀預設", "Appearance Presets|Outfit Presets", "外観プリセット", "외형 프리셋", "Пресеты внешности"},
    {"外观", "外觀", "Appearance", "外観", "외형", "Внешность"},
    {"状态|形态", "狀態|形態", "State|Form", "状態|形態", "상태|형태", "Состояние|Форма"},
    {"模式", "模式", "Mode", "モード", "모드", "Режим"},
    {"开关|切换", "開關|切換", "Toggle|Switch", "切替|トグル", "토글|전환", "Переключатель"},
    {"默认显示|默认状态|默认|原版|标准|常规", "預設顯示|預設狀態|預設|原版|標準", "Default|Vanilla|Standard|Original", "デフォルト|標準|オリジナル", "기본|기본값|원본", "По умолчанию|Стандарт"},
    {"完整|全套|完整版|正常", "完整|全套|完整版|正常", "Full|Complete|Normal", "フル|完全|通常", "전체|완전|일반", "Полный|Обычный"},
    {"全部显示|全显", "全部顯示|全顯", "Show All", "すべて表示", "모두 표시", "Показать всё"},
    {"全部隐藏|全隐", "全部隱藏|全隱", "Hide All", "すべて非表示", "모두 숨기기", "Скрыть всё"},
    {"全部还原|一键还原|恢复默认|全部重置", "全部還原|一鍵還原|恢復預設|全部重設", "Restore All|Reset All|Reset Defaults", "すべて復元|初期化|デフォルトに戻す", "모두 복원|전체 초기화|기본값 복원", "Сбросить всё|Восстановить всё"},
    {"显示|开启|打开|启用|穿戴|保留|有", "顯示|開啟|打開|啟用|穿戴|有", "Show|On|Enabled|Equipped|Yes", "表示|オン|有効|着用|あり", "표시|켜짐|활성|착용|있음", "Показать|Вкл.|Надето"},
    {"隐藏|关闭|移除|去除|去掉|脱下|无", "隱藏|關閉|移除|去除|脫下|無", "Hide|Hidden|Off|Disabled|Removed|None", "非表示|オフ|無効|外す|なし", "숨김|꺼짐|비활성|제거|없음", "Скрыть|Выкл.|Снято|Нет"},
    {"半透|半透明|透明|透视|轻纱|薄纱", "半透|半透明|透明|透視|薄紗", "Translucent|Transparent|Sheer", "半透明|透明|シアー", "반투명|투명|시스루", "Полупрозрачный|Прозрачный"},
    {"不透明|实心", "不透明|實心", "Opaque|Solid", "不透明", "불투명", "Непрозрачный"},
    {"破损|战损|爆衣|受损|撕裂", "破損|戰損|爆衣|受損", "Damaged|Battle-Damaged|Torn", "破損|ダメージ", "파손|전투 손상", "Повреждённый|Порванный"},
    {"精简|清爽|清凉|轻装|简易", "精簡|清爽|清涼|輕裝", "Light|Lite|Minimal|Simple", "軽装|シンプル|ライト", "경장|심플|라이트", "Облегчённый|Лёгкий"},
    {"半脱|半开|微开", "半脫|半開", "Half-Off|Half|Partial", "半脱ぎ|半分", "반쯤|절반", "Наполовину"},
    {"槽位控制|自定义槽位", "槽位控制|自訂槽位", "Slot Controls|Custom Slots", "スロット制御|カスタムスロット", "슬롯 제어|커스텀 슬롯", "Управление слотами"},
    {"槽位组", "槽位組", "Slot Group", "スロットグループ", "슬롯 그룹", "Группа слотов"},
    {"材质槽|槽位", "材質槽|槽位", "Material Slot|Slot", "マテリアルスロット|スロット", "머티리얼 슬롯|슬롯", "Слот материала|Слот"},
    {"作者预设", "作者預設", "Author Preset", "作者プリセット", "제작자 프리셋", "Пресет автора"},
    {"预设", "預設", "Preset", "プリセット", "프리셋", "Пресет"},
    {"还原|重置", "還原|重設", "Restore|Reset", "復元|リセット", "복원|초기화", "Сброс|Восстановить"},

    // --- Body, Morphs, Physics & Materials ---
    {"身体|身材|体型|躯干|肉体", "身體|身材|體型", "Body|Figure", "ボディ|体型", "바디|체형", "Тело|Фигура"},
    {"胸部|胸围|丰满|胸型|胸|欧派", "胸部|胸圍|豐滿|胸型", "Bust|Chest|Breasts", "バスト|胸", "가슴|바스트", "Грудь|Бюст"},
    {"腰部|腰围|细腰|腰", "腰部|腰圍|細腰", "Waist", "ウエスト|腰", "허리", "Талия"},
    {"臀部|臀围|翘臀|屁股|臀", "臀部|臀圍|翹臀", "Hip|Hips|Butt", "ヒップ|尻", "힙|엉덩이", "Бёдра|Ягодицы"},
    {"大腿|腿部|腿围|双腿|腿", "大腿|腿部|腿圍", "Thigh|Thighs|Legs", "太もも|脚", "허벅지|다리", "Бёдра|Ноги"},
    {"脸部|面部|脸型|脸", "臉部|面部|臉型", "Face", "顔|フェイス", "얼굴", "Лицо"},
    {"眼睛|瞳孔|眼瞳|眼妆", "眼睛|瞳孔", "Eyes|Eye", "目|瞳", "눈|눈동자", "Глаза"},
    {"表情|微笑|脸红|眨眼", "表情|微笑|臉紅|眨眼", "Expression|Smile|Blush|Blink", "表情|笑顔|赤面|まばたき", "표정|미소|홍조|깜빡임", "Выражение|Улыбка|Румянец"},
    {"皮肤|肌肤|肤色", "皮膚|肌膚|膚色", "Skin|Skin Tone", "肌|スキン", "피부", "Кожа"},
    {"大小|尺寸|大小调节|缩放|比例", "大小|尺寸|縮放|比例", "Size|Scale|Proportion", "サイズ|大きさ|スケール", "크기|사이즈|비율", "Размер|Масштаб"},
    {"长度", "長度", "Length", "長さ", "길이", "Длина"},
    {"宽度|粗细", "寬度|粗細", "Width|Thickness", "幅|太さ", "너비|두께", "Ширина|Толщина"},
    {"高度", "高度", "Height", "高さ", "높이", "Высота"},
    {"强度|力度", "強度|力度", "Intensity|Strength", "強度|強さ", "강도|세기", "Интенсивность|Сила"},
    {"物理|晃动|抖动|乳摇|裙摆物理", "物理|晃動|抖動", "Physics|Jiggle|Bounce", "物理|揺れ", "물리|흔들림", "Физика|Колебания"},
    {"弹性|弹力|柔软度|软度", "彈性|柔軟度", "Elasticity|Softness|Bounciness", "弾力|柔らかさ", "탄성|부드러움", "Упругость|Мягкость"},
    {"刚度|硬度", "剛度|硬度", "Stiffness", "硬さ|剛性", "강성|단단함", "Жёсткость"},
    {"阻尼", "阻尼", "Damping", "減衰|ダンピング", "감쇠|댐핑", "Затухание"},
    {"重力", "重力", "Gravity", "重力", "중력", "Гравитация"},
    {"风力|风速|风", "風力|風速", "Wind|Wind Force", "風力|風", "바람|풍력", "Ветер"},
    {"透明度|不透明度|透明值|透度", "透明度|不透明度", "Opacity|Transparency|Alpha", "透明度|不透明度", "투명도|불투명도", "Прозрачность|Непрозрачность"},
    {"湿润度|湿润|湿身|水润|汗水|水珠", "濕潤度|濕潤|濕身|水潤|汗水", "Wetness|Wet|Sweat|Moisture", "濡れ|湿り気|汗", "젖음|습기|땀", "Влажность|Мокрый|Пот"},
    {"油亮|油光|光泽|高光|反光", "油亮|油光|光澤|高光|反光", "Gloss|Specular|Shine|Oily", "光沢|ツヤ|スペキュラ", "광택|윤기|하이라이트", "Блеск|Глянец"},
    {"粗糙度", "粗糙度", "Roughness", "ラフネス|粗さ", "거칠기|러프니스", "Шероховатость"},
    {"金属度", "金屬度", "Metallic", "メタリック|金属感", "금속성|메탈릭", "Металличность"},
    {"自发光|发光|辉光", "自發光|發光|輝光", "Emissive|Glow|Bloom", "発光|エミッシブ", "발광|글로우", "Свечение|Эмиссия"},
    {"亮度|明度", "亮度|明度", "Brightness", "明るさ", "밝기", "Яркость"},
    {"饱和度", "飽和度", "Saturation", "彩度", "채도", "Насыщенность"},
    {"色调|色相", "色調|色相", "Hue|Tint", "色相|色調", "색조|색상", "Оттенок|Тон"},
    {"颜色|色彩", "顏色|色彩", "Color|Colour", "カラー|色", "색상|컬러", "Цвет"},
    {"描边|轮廓线|描边粗细|勾边", "描邊|輪廓線|描邊粗細", "Outline|Outline Width", "アウトライン|輪郭線", "외곽선|윤곽선", "Контур|Обводка"},
    {"阴影|暗部", "陰影|暗部", "Shadow|Shading", "影|シャドウ", "그림자|음영", "Тень|Затенение"},
    {"材质|贴图", "材質|貼圖", "Material|Texture", "マテリアル|テクスチャ", "머티리얼|텍스처", "Материал|Текстура"},
    {"启用粒子特效 (Niagara)", "啟用粒子特效 (Niagara)", "Enable Niagara VFX", "Niagara エフェクトを有効化", "Niagara 파티클 이펙트 켜기", "Включить эффекты Niagara"},
    {"粒子特效|粒子|特效|光效", "粒子特效|粒子|特效|光效", "VFX|Particles|Effects|Effect", "エフェクト|パーティクル|VFX", "이펙트|파티클|VFX", "Эффекты|Частицы|VFX"},
    {"动画|动作|姿势|待机|舞蹈", "動畫|動作|姿勢|待機|舞蹈", "Animation|Pose|Idle|Dance", "アニメ|モーション|ポーズ|ダンス", "애니메이션|포즈|대기|댄스", "Анимация|Поза|Танец"},
    {"速度|速率|倍率", "速度|速率|倍率", "Speed|Rate|Multiplier", "速度|倍率", "속도|배율", "Скорость|Множитель"},
    {"交互|互动|触碰|拖拽", "互動|觸碰|拖曳", "Interact|Interaction|Touch|Drag", "インタラクト|タッチ|ドラッグ", "상호작용|터치|드래그", "Интерактив|Касание"},

    // --- Colors, Directions & Common Modifiers ---
    {"黑色|黑", "黑色|黑", "Black", "黒|ブラック", "검정|블랙", "Чёрный"},
    {"白色|白", "白色|白", "White", "白|ホワイト", "흰색|화이트", "Белый"},
    {"红色|红", "紅色|紅", "Red", "赤|レッド", "빨강|레드", "Красный"},
    {"粉色|粉红|粉", "粉色|粉紅", "Pink", "ピンク", "핑크|분홍", "Розовый"},
    {"蓝色|蓝", "藍色|藍", "Blue", "青|ブルー", "파랑|블루", "Синий"},
    {"紫色|紫", "紫色|紫", "Purple|Violet", "紫|パープル", "보라|퍼플", "Фиолетовый"},
    {"金色|金", "金色|金", "Gold|Golden", "金|ゴールド", "금색|골드", "Золотой"},
    {"银色|银", "銀色|銀", "Silver", "銀|シルバー", "은색|실버", "Серебряный"},
    {"左侧|左", "左側|左", "Left", "左", "왼쪽", "Левый"},
    {"右侧|右", "右側|右", "Right", "右", "오른쪽", "Правый"},
    {"上部|上方|上", "上部|上方|上", "Top|Upper", "上", "상단|위", "Верхний"},
    {"下部|下方|下", "下部|下方|下", "Bottom|Lower", "下", "하단|아래", "Нижний"},
    {"前方|前面|前", "前方|前面|前", "Front", "前", "앞", "Передний"},
    {"后方|后面|背后|后", "後方|後面|背後|後", "Back|Rear", "後ろ|背面", "뒤|후면", "Задний"},
    {"内层|内部|里", "內層|內部", "Inner", "内側|インナー", "안쪽|내부", "Внутренний"},
    {"外层|外部", "外層|外部", "Outer", "外側|アウター", "바깥쪽|외부", "Внешний"},
    {"大|高|强", "大|高|強", "Large|High|Strong", "大|高|強", "크게|높음|강함", "Большой|Высокий"},
    {"中|中等", "中|中等", "Medium|Mid", "中", "중간", "Средний"},
    {"小|低|弱", "小|低|弱", "Small|Low|Weak", "小|低|弱", "작게|낮음|약함", "Малый|Низкий"},
    {"全局|全域", "全域|全局", "Global", "全体|グローバル", "전역|글로벌", "Глобальный"},
    {"自定义", "自訂", "Custom", "カスタム", "커스텀", "Свой"},
};

// ============================================================================
// 4. UTF-8 Codepoint Helpers & Script Detection
// ============================================================================

uint32_t NextUtf8Codepoint(std::string_view s, size_t& i) {
    const unsigned char c0 = static_cast<unsigned char>(s[i]);
    if (c0 < 0x80) {
        ++i;
        return c0;
    }
    if ((c0 & 0xE0) == 0xC0 && i + 1 < s.size() &&
        (static_cast<unsigned char>(s[i + 1]) & 0xC0u) == 0x80u) {
        const uint32_t cp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
        i += 2;
        return cp;
    }
    if ((c0 & 0xF0) == 0xE0 && i + 2 < s.size() &&
        (static_cast<unsigned char>(s[i + 1]) & 0xC0u) == 0x80u &&
        (static_cast<unsigned char>(s[i + 2]) & 0xC0u) == 0x80u) {
        const uint32_t cp = ((c0 & 0x0Fu) << 12) |
                            ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                            (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
        i += 3;
        return cp;
    }
    if ((c0 & 0xF8) == 0xF0 && i + 3 < s.size() &&
        (static_cast<unsigned char>(s[i + 1]) & 0xC0u) == 0x80u &&
        (static_cast<unsigned char>(s[i + 2]) & 0xC0u) == 0x80u &&
        (static_cast<unsigned char>(s[i + 3]) & 0xC0u) == 0x80u) {
        const uint32_t cp = ((c0 & 0x07u) << 18) |
                            ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                            ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                            (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
        i += 4;
        return cp;
    }
    ++i;
    return c0;
}

std::string NormalizeLookupKey(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    bool prev_space = true;
    for (size_t i = 0; i < raw.size();) {
        const unsigned char b = static_cast<unsigned char>(raw[i]);
        if (b < 0x80) {
            if (std::isspace(b)) {
                if (!prev_space) {
                    out.push_back(' ');
                    prev_space = true;
                }
            } else {
                out.push_back(static_cast<char>(std::tolower(b)));
                prev_space = false;
            }
            ++i;
            continue;
        }
        // Lowercase basic Cyrillic uppercase А..Я (U+0410..U+042F -> U+0430..U+044F) & Ё (U+0401 -> U+0451)
        const size_t start = i;
        const uint32_t cp = NextUtf8Codepoint(raw, i);
        if (cp >= 0x0410u && cp <= 0x042Fu) {
            const uint32_t lc = cp + 0x20u;
            out.push_back(static_cast<char>(0xC0u | (lc >> 6)));
            out.push_back(static_cast<char>(0x80u | (lc & 0x3Fu)));
        } else if (cp == 0x0401u) {
            const uint32_t lc = 0x0451u;
            out.push_back(static_cast<char>(0xC0u | (lc >> 6)));
            out.push_back(static_cast<char>(0x80u | (lc & 0x3Fu)));
        } else {
            out.append(raw.data() + start, i - start);
        }
        prev_space = false;
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string FirstPipeToken(const char* pipe_list) {
    if (!pipe_list) return {};
    std::string_view sv(pipe_list);
    const size_t p = sv.find('|');
    return TrimCopy(p == std::string_view::npos ? sv : sv.substr(0, p));
}

struct BuiltinGlossaryIndex {
    std::vector<std::array<std::string, static_cast<size_t>(BuiltinLang::Count)>> canonical;
    std::unordered_map<std::string, size_t> term_to_row;
    size_t max_cjk_token_bytes = 24;
};

const BuiltinGlossaryIndex& GetBuiltinGlossaryIndex() {
    static const BuiltinGlossaryIndex kIdx = []() {
        BuiltinGlossaryIndex idx;
        const size_t n = sizeof(kBuiltinGlossary) / sizeof(kBuiltinGlossary[0]);
        idx.canonical.resize(n);
        idx.term_to_row.reserve(n * 10);
        for (size_t ri = 0; ri < n; ++ri) {
            const auto& r = kBuiltinGlossary[ri];
            const char* cols[6] = {r.zh, r.zh_tw, r.en, r.ja, r.ko, r.ru};
            for (size_t ci = 0; ci < 6; ++ci) {
                idx.canonical[ri][ci] = FirstPipeToken(cols[ci]);
                if (!cols[ci]) continue;
                std::string_view sv(cols[ci]);
                size_t start = 0;
                while (start <= sv.size()) {
                    const size_t bar = sv.find('|', start);
                    const std::string tok = NormalizeLookupKey(
                        bar == std::string_view::npos ? sv.substr(start) : sv.substr(start, bar - start));
                    if (!tok.empty()) {
                        idx.term_to_row.emplace(tok, ri);
                        if (tok.size() > idx.max_cjk_token_bytes) {
                            idx.max_cjk_token_bytes = std::min<size_t>(tok.size(), 64u);
                        }
                    }
                    if (bar == std::string_view::npos) break;
                    start = bar + 1;
                }
            }
        }
        return idx;
    }();
    return kIdx;
}

// ============================================================================
// 5. Thread-Safe External Extensions Registry
// ============================================================================

std::mutex g_ext_i18n_mu;
std::shared_ptr<const ExternalI18nData> g_ext_i18n_snap;
std::atomic<uint64_t> g_ext_i18n_rev{0};

std::string UnescapeIniUiValue(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            const char nx = raw[i + 1];
            if (nx == 'n') { out.push_back('\n'); ++i; continue; }
            if (nx == 't') { out.push_back('\t'); ++i; continue; }
            if (nx == '\\') { out.push_back('\\'); ++i; continue; }
        }
        out.push_back(raw[i]);
    }
    return out;
}

std::string LookupConceptInTarget(
    std::string_view norm_term,
    std::string_view target_lang_code,
    const ExternalI18nData* ext_snap) {
    if (norm_term.empty()) return {};
    const std::string key(norm_term);

    // 1) User direct override [Override.<target_lang>]
    if (ext_snap) {
        if (const auto oit = ext_snap->direct_overrides.find(std::string(target_lang_code));
            oit != ext_snap->direct_overrides.end()) {
            if (const auto tit = oit->second.find(key); tit != oit->second.end() && !tit->second.empty()) {
                return tit->second;
            }
        }
        // 2) User multi-language glossary [Glossary]
        if (const auto uit = ext_snap->user_term_index.find(key); uit != ext_snap->user_term_index.end()) {
            const auto& uc = ext_snap->user_concepts[uit->second];
            if (const auto lit = uc.by_lang.find(std::string(target_lang_code));
                lit != uc.by_lang.end() && !lit->second.empty()) {
                return lit->second;
            }
        }
    }

    // 3) Embedded 6-language glossary
    const BuiltinLang bl = TryParseBuiltinLang(target_lang_code);
    if (bl != BuiltinLang::Count) {
        const auto& idx = GetBuiltinGlossaryIndex();
        if (const auto it = idx.term_to_row.find(key); it != idx.term_to_row.end()) {
            return idx.canonical[it->second][static_cast<size_t>(bl)];
        }
    }
    return {};
}

bool TryTranslateTemplatePattern(
    std::string_view trimmed,
    std::string_view target_lang_code,
    std::string& out) {
    auto emit_fmt = [&](const char* zh, const char* tw, const char* en, const char* ja, const char* ko, const char* ru,
                        const std::string& a, const std::string& b = {}) -> bool {
        const BuiltinLang bl = TryParseBuiltinLang(target_lang_code);
        const char* fmt = en;
        if (bl == BuiltinLang::ZhHans) fmt = zh;
        else if (bl == BuiltinLang::ZhHant) fmt = tw;
        else if (bl == BuiltinLang::En) fmt = en;
        else if (bl == BuiltinLang::Ja) fmt = ja;
        else if (bl == BuiltinLang::Ko) fmt = ko;
        else if (bl == BuiltinLang::Ru) fmt = ru;
        else return false;
        char buf[256];
        if (b.empty()) std::snprintf(buf, sizeof(buf), fmt, a.c_str());
        else std::snprintf(buf, sizeof(buf), fmt, a.c_str(), b.c_str());
        out = buf;
        return true;
    };

    auto strip_prefix_ci = [](std::string_view s, std::string_view pref, std::string& tail) -> bool {
        if (s.size() <= pref.size()) return false;
        if (!StartsWithIgnoreCase(s, pref)) return false;
        tail = TrimCopy(s.substr(pref.size()));
        return !tail.empty();
    };
    auto is_digits_or_list = [](std::string_view s) -> bool {
        if (s.empty()) return false;
        bool has_digit = false;
        for (unsigned char c : s) {
            if (std::isdigit(c)) has_digit = true;
            else if (c != ',' && c != ' ' && c != '-' && c != '+') return false;
        }
        return has_digit;
    };

    std::string tail;
    // Pattern 1: "作者预设 N (隐藏 1, 2)" / "Author Preset N (Hide 1, 2)"
    if (strip_prefix_ci(trimmed, "作者预设 ", tail) || strip_prefix_ci(trimmed, "作者預設 ", tail) ||
        strip_prefix_ci(trimmed, "Author Preset ", tail)) {
        const size_t lp = tail.find('(');
        const size_t rp = tail.rfind(')');
        if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
            const std::string num = TrimCopy(std::string_view(tail).substr(0, lp));
            std::string inner = TrimCopy(std::string_view(tail).substr(lp + 1, rp - lp - 1));
            std::string slots;
            if (is_digits_or_list(num) &&
                (strip_prefix_ci(inner, "隐藏 ", slots) || strip_prefix_ci(inner, "隱藏 ", slots) ||
                 strip_prefix_ci(inner, "Hide ", slots))) {
                return emit_fmt(
                    "作者预设 %s (隐藏 %s)", "作者預設 %s (隱藏 %s)", "Author Preset %s (Hide %s)",
                    "作者プリセット %s (非表示 %s)", "제작자 프리셋 %s (숨김 %s)", "Пресет автора %s (скрыть %s)",
                    num, slots);
            }
        }
    }

    // Pattern 2: "隐藏槽位 N" / "Hide Slot N"
    if ((strip_prefix_ci(trimmed, "隐藏槽位 ", tail) || strip_prefix_ci(trimmed, "隱藏槽位 ", tail) ||
         strip_prefix_ci(trimmed, "隐藏槽位", tail) || strip_prefix_ci(trimmed, "Hide Slot ", tail)) &&
        is_digits_or_list(tail)) {
        return emit_fmt(
            "隐藏槽位 %s", "隱藏槽位 %s", "Hide Slot %s",
            "スロット %s を非表示", "슬롯 %s 숨기기", "Скрыть слот %s", tail);
    }

    // Pattern 3: "透明 N%" / "Opacity N%"
    if (trimmed.size() >= 3 && trimmed.back() == '%') {
        const std::string_view no_pct = trimmed.substr(0, trimmed.size() - 1);
        if ((strip_prefix_ci(no_pct, "透明 ", tail) || strip_prefix_ci(no_pct, "透明", tail) ||
             strip_prefix_ci(no_pct, "Opacity ", tail) || strip_prefix_ci(no_pct, "透明度 ", tail)) &&
            is_digits_or_list(tail)) {
            return emit_fmt(
                "透明 %s%%", "透明 %s%%", "Opacity %s%%",
                "透明度 %s%%", "불투명도 %s%%", "Прозрачность %s%%", tail);
        }
    }

    // Pattern 4: "预设 N" / "Preset N"
    if ((strip_prefix_ci(trimmed, "预设 ", tail) || strip_prefix_ci(trimmed, "預設 ", tail) ||
         strip_prefix_ci(trimmed, "Preset ", tail) || strip_prefix_ci(trimmed, "プリセット ", tail) ||
         strip_prefix_ci(trimmed, "프리셋 ", tail) || strip_prefix_ci(trimmed, "Пресет ", tail)) &&
        is_digits_or_list(tail)) {
        return emit_fmt(
            "预设 %s", "預設 %s", "Preset %s",
            "プリセット %s", "프리셋 %s", "Пресет %s", tail);
    }

    // Pattern 5: "槽位组 N" / "Slot Group N"
    if ((strip_prefix_ci(trimmed, "槽位组 ", tail) || strip_prefix_ci(trimmed, "槽位組 ", tail) ||
         strip_prefix_ci(trimmed, "Slot Group ", tail)) &&
        is_digits_or_list(tail)) {
        return emit_fmt(
            "槽位组 %s", "槽位組 %s", "Slot Group %s",
            "スロットグループ %s", "슬롯 그룹 %s", "Группа слотов %s", tail);
    }

    // Pattern 6: "状态 N" / "State N"
    if ((strip_prefix_ci(trimmed, "状态 ", tail) || strip_prefix_ci(trimmed, "狀態 ", tail) ||
         strip_prefix_ci(trimmed, "State ", tail)) &&
        is_digits_or_list(tail)) {
        return emit_fmt(
            "状态 %s", "狀態 %s", "State %s",
            "状態 %s", "상태 %s", "Состояние %s", tail);
    }

    return false;
}

bool IsNumberOrPunctOnly(std::string_view s) {
    if (s.empty()) return true;
    for (unsigned char c : s) {
        if (c >= 0x80) return false;
        if (std::isalpha(c)) return false;
    }
    return true;
}

bool IsSpaceSeparatedLanguage(std::string_view lang_code) {
    return lang_code != "zh" && lang_code != "zh-tw" && lang_code != "ja";
}

// Translates a single atomic segment (no ' · ' / ' / ' separators) with a strict 100% coverage gate:
// returns true ONLY if every semantic token matched the glossary (never produces half-translated gibberish!).
bool TranslateSegmentStrict(
    std::string_view segment,
    std::string_view target_lang_code,
    const ExternalI18nData* ext_snap,
    std::string& out_translated) {
    const std::string trimmed = TrimCopy(segment);
    if (trimmed.empty() || IsNumberOrPunctOnly(trimmed)) return false;

    // 1) Exact glossary/override match
    const std::string norm = NormalizeLookupKey(trimmed);
    if (std::string hit = LookupConceptInTarget(norm, target_lang_code, ext_snap); !hit.empty()) {
        out_translated = std::move(hit);
        return out_translated != trimmed;
    }

    // 2) Structured template match (numbers/slots/percentages)
    if (TryTranslateTemplatePattern(trimmed, target_lang_code, out_translated)) {
        return out_translated != trimmed;
    }

    // 3) Greedy longest-match composite segmentation (strict 100% coverage!)
    //    Handles e.g. "裙摆透明度" -> "Skirt Hem" + "Opacity", "Black Stockings" -> "黑丝",
    //    "外套 1" -> "Coat 1", "Skirt Opacity" -> "裙子透明度".
    const std::string_view script = DetectTextScript(trimmed);
    std::vector<std::string> pieces;
    bool any_translated = false;

    if (script == "zh" || script == "ja") {
        // UTF-8 codepoint offsets for greedy longest match across CJK characters + trailing digits
        std::vector<size_t> cp_pos;
        for (size_t i = 0; i < trimmed.size();) {
            cp_pos.push_back(i);
            NextUtf8Codepoint(trimmed, i);
        }
        cp_pos.push_back(trimmed.size());

        size_t ci = 0;
        const size_t n_cp = cp_pos.size() - 1;
        while (ci < n_cp) {
            const size_t byte_i = cp_pos[ci];
            const unsigned char b = static_cast<unsigned char>(trimmed[byte_i]);
            if (std::isspace(b)) {
                ++ci;
                continue;
            }
            // Pass through pure numeric/unit tokens (e.g. "1", "50%", "0")
            if (std::isdigit(b)) {
                size_t cj = ci + 1;
                while (cj < n_cp) {
                    const unsigned char bj = static_cast<unsigned char>(trimmed[cp_pos[cj]]);
                    if (std::isdigit(bj) || bj == '.' || bj == '%') ++cj;
                    else break;
                }
                pieces.emplace_back(trimmed.substr(cp_pos[ci], cp_pos[cj] - cp_pos[ci]));
                ci = cj;
                continue;
            }
            // Try longest glossary match from 8 codepoints down to 1
            bool matched_here = false;
            const size_t max_len = std::min<size_t>(n_cp - ci, 8u);
            for (size_t len = max_len; len >= 1; --len) {
                const std::string_view sub(trimmed.data() + cp_pos[ci], cp_pos[ci + len] - cp_pos[ci]);
                const std::string sub_norm = NormalizeLookupKey(sub);
                std::string hit = LookupConceptInTarget(sub_norm, target_lang_code, ext_snap);
                if (!hit.empty()) {
                    pieces.push_back(std::move(hit));
                    any_translated = true;
                    matched_here = true;
                    ci += len;
                    break;
                }
            }
            if (!matched_here) return false; // Strict 100% coverage gate!
        }
    } else {
        // Whitespace / underscore / hyphen word-based longest match (1..3 words) for EN/KO/RU
        std::vector<std::string> words;
        size_t i = 0;
        while (i < trimmed.size()) {
            while (i < trimmed.size() && (std::isspace(static_cast<unsigned char>(trimmed[i])) ||
                                          trimmed[i] == '_' || trimmed[i] == '-')) {
                ++i;
            }
            if (i >= trimmed.size()) break;
            size_t j = i;
            while (j < trimmed.size() && !std::isspace(static_cast<unsigned char>(trimmed[j])) &&
                   trimmed[j] != '_' && trimmed[j] != '-') {
                ++j;
            }
            words.push_back(trimmed.substr(i, j - i));
            i = j;
        }
        if (words.empty()) return false;
        size_t wi = 0;
        while (wi < words.size()) {
            if (IsNumberOrPunctOnly(words[wi])) {
                pieces.push_back(words[wi]);
                ++wi;
                continue;
            }
            bool matched_here = false;
            const size_t max_w = std::min<size_t>(words.size() - wi, 3u);
            for (size_t span = max_w; span >= 1; --span) {
                std::string joined;
                for (size_t k = 0; k < span; ++k) {
                    if (k > 0) joined.push_back(' ');
                    joined += words[wi + k];
                }
                std::string hit = LookupConceptInTarget(NormalizeLookupKey(joined), target_lang_code, ext_snap);
                if (!hit.empty()) {
                    pieces.push_back(std::move(hit));
                    any_translated = true;
                    matched_here = true;
                    wi += span;
                    break;
                }
            }
            if (!matched_here) return false; // Strict 100% coverage gate!
        }
    }

    if (!any_translated || pieces.empty()) return false;
    const bool use_spaces = IsSpaceSeparatedLanguage(target_lang_code);
    std::string joined;
    for (size_t pi = 0; pi < pieces.size(); ++pi) {
        if (pi > 0) {
            const bool prev_ascii = !pieces[pi - 1].empty() && static_cast<unsigned char>(pieces[pi - 1].back()) < 0x80;
            const bool cur_ascii = !pieces[pi].empty() && static_cast<unsigned char>(pieces[pi].front()) < 0x80;
            if (use_spaces || prev_ascii || cur_ascii) joined.push_back(' ');
        }
        joined += pieces[pi];
    }
    if (joined == trimmed) return false;
    out_translated = std::move(joined);
    return true;
}

bool TryTranslateCompositeText(
    std::string_view raw_text,
    std::string_view target_lang_code,
    const ExternalI18nData* ext_snap,
    std::string& out_result) {
    const std::string trimmed = TrimCopy(raw_text);
    if (trimmed.empty()) return false;

    // 1) Whole-string strict translation first (handles exact phrases, templates, and CJK/Latin composites)
    if (TranslateSegmentStrict(trimmed, target_lang_code, ext_snap, out_result)) {
        return true;
    }

    // 2) Parenthesized suffix pattern: "<Base> (<Detail>)" (e.g. "外套 (半透)", "Jacket (Half)")
    const size_t lp = trimmed.find('(');
    const size_t rp = trimmed.rfind(')');
    if (lp != std::string::npos && rp == trimmed.size() - 1 && rp > lp + 1) {
        const std::string base = TrimCopy(std::string_view(trimmed).substr(0, lp));
        const std::string inside = TrimCopy(std::string_view(trimmed).substr(lp + 1, rp - lp - 1));
        std::string base_tr = base;
        std::string inside_tr = inside;
        const bool b_ok = !base.empty() && TranslateSegmentStrict(base, target_lang_code, ext_snap, base_tr);
        const bool i_ok = !inside.empty() && TranslateSegmentStrict(inside, target_lang_code, ext_snap, inside_tr);
        // Accept if both translated, OR one translated and the other is an ASCII proper name/number (e.g. "Rosy (隐藏)")
        const bool base_passable = b_ok || base.empty() || DetectTextScript(base) == "en" || IsNumberOrPunctOnly(base);
        const bool inside_passable = i_ok || inside.empty() || DetectTextScript(inside) == "en" || IsNumberOrPunctOnly(inside);
        if ((b_ok || i_ok) && base_passable && inside_passable) {
            out_result = base_tr + " (" + inside_tr + ")";
            return out_result != trimmed;
        }
    }

    // 3) Delimited multi-part headers: " · ", " / ", " | " (e.g. "Rosy · 槽位控制", "外套 / 披风")
    static constexpr std::string_view kDelims[] = {" · ", " / ", " | ", "/"};
    for (std::string_view delim : kDelims) {
        if (trimmed.find(delim) == std::string::npos) continue;
        std::vector<std::string> segs;
        size_t start = 0;
        while (start <= trimmed.size()) {
            const size_t pos = trimmed.find(delim, start);
            segs.push_back(TrimCopy(pos == std::string::npos
                                        ? std::string_view(trimmed).substr(start)
                                        : std::string_view(trimmed).substr(start, pos - start)));
            if (pos == std::string::npos) break;
            start = pos + delim.size();
        }
        if (segs.size() < 2) continue;
        bool any_changed = false;
        std::string rebuilt;
        for (size_t si = 0; si < segs.size(); ++si) {
            if (si > 0) rebuilt += delim;
            std::string tr;
            if (TranslateSegmentStrict(segs[si], target_lang_code, ext_snap, tr)) {
                rebuilt += tr;
                any_changed = true;
            } else {
                rebuilt += segs[si];
            }
        }
        if (any_changed && rebuilt != trimmed) {
            out_result = std::move(rebuilt);
            return true;
        }
    }

    return false;
}

std::string ExtractPrintfSpecifiers(const char* fmt) {
    std::string sig;
    if (!fmt) return sig;
    for (size_t i = 0; fmt[i] != '\0'; ++i) {
        if (fmt[i] != '%') continue;
        if (fmt[i + 1] == '%') {
            ++i;
            continue;
        }
        sig.push_back('%');
        ++i;
        while (fmt[i] != '\0' && (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' || fmt[i] == '#' || fmt[i] == '0')) {
            ++i;
        }
        while (fmt[i] != '\0' && std::isdigit(static_cast<unsigned char>(fmt[i]))) ++i;
        if (fmt[i] == '.') {
            ++i;
            while (fmt[i] != '\0' && std::isdigit(static_cast<unsigned char>(fmt[i]))) ++i;
        }
        while (fmt[i] != '\0' && (fmt[i] == 'l' || fmt[i] == 'z' || fmt[i] == 'h')) {
            sig.push_back(fmt[i]);
            ++i;
        }
        if (fmt[i] == '\0') {
            // Dangling trailing '%' is malformed for printf; flag it and stop BEFORE the loop's ++i can read past NUL!
            sig += "<INVALID>;";
            break;
        }
        sig.push_back(fmt[i]);
        sig.push_back(';');
    }
    return sig;
}

} // namespace

// ============================================================================
// 6. Public API
// ============================================================================

std::vector<SpfLanguageOption> ListAvailableLanguages(const ExternalI18nData* ext_snap) {
    std::vector<SpfLanguageOption> out;
    out.reserve(static_cast<size_t>(BuiltinLang::Count) + (ext_snap ? ext_snap->ui_packs.size() : 0u));
    for (const auto& m : kBuiltinLangs) {
        out.push_back({m.code, m.native_name, m.short_tag, "en", true});
    }
    if (ext_snap) {
        for (const auto& pack : ext_snap->ui_packs) {
            bool merged = false;
            for (auto& ex : out) {
                if (ex.code == pack.meta.code) {
                    if (!pack.meta.native_name.empty()) ex.native_name = pack.meta.native_name;
                    if (!pack.meta.short_tag.empty()) ex.short_tag = pack.meta.short_tag;
                    merged = true;
                    break;
                }
            }
            if (!merged) out.push_back(pack.meta);
        }
    }
    return out;
}

std::string GetLanguageShortTag(std::string_view canonical_code, const ExternalI18nData* ext_snap) {
    if (ext_snap) {
        for (const auto& p : ext_snap->ui_packs) {
            if (p.meta.code == canonical_code && !p.meta.short_tag.empty()) return p.meta.short_tag;
        }
    }
    const BuiltinLang bl = TryParseBuiltinLang(canonical_code);
    if (bl != BuiltinLang::Count) return kBuiltinLangs[static_cast<size_t>(bl)].short_tag;
    std::string up(canonical_code);
    for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return up.empty() ? "EN" : up;
}

std::string GetLanguageNativeName(std::string_view canonical_code, const ExternalI18nData* ext_snap) {
    if (ext_snap) {
        for (const auto& p : ext_snap->ui_packs) {
            if (p.meta.code == canonical_code && !p.meta.native_name.empty()) return p.meta.native_name;
        }
    }
    const BuiltinLang bl = TryParseBuiltinLang(canonical_code);
    if (bl != BuiltinLang::Count) return kBuiltinLangs[static_cast<size_t>(bl)].native_name;
    return std::string(canonical_code);
}

void ReloadExternalI18nExtensions(const std::string& data_root_dir) {
    auto next = std::make_shared<ExternalI18nData>();
    next->revision = g_ext_i18n_rev.fetch_add(1, std::memory_order_relaxed) + 1;

    if (!data_root_dir.empty()) {
        std::filesystem::path root;
        std::error_code ec;
        if (Utf8ToPathSafe(data_root_dir, root) && std::filesystem::is_directory(root, ec) && !ec) {
            // 1) Scan optional _SPF\i18n\ui.<lang>.ini packs
            const std::filesystem::path i18n_dir = root / "i18n";
            if (std::filesystem::is_directory(i18n_dir, ec) && !ec) {
                std::vector<std::filesystem::path> ui_files;
                for (const auto& de : std::filesystem::directory_iterator(i18n_dir, ec)) {
                    if (ec) break;
                    if (!de.is_regular_file(ec) || ec) continue;
                    const std::string fn = ToLowerAscii(de.path().filename().u8string());
                    if (StartsWithIgnoreCase(fn, "ui.") && fn.size() > 7 &&
                        fn.compare(fn.size() - 4, 4, ".ini") == 0) {
                        ui_files.push_back(de.path());
                    }
                }
                std::sort(ui_files.begin(), ui_files.end());
                for (const auto& fpath : ui_files) {
                    IniDocument doc;
                    if (!ParseIniFile(fpath.u8string(), doc)) continue;
                    const std::string fn = fpath.filename().u8string();
                    const std::string fname_code = NormalizeLangCode(fn.substr(3, fn.size() - 7));
                    std::string code = fname_code;
                    std::string name;
                    std::string short_tag;
                    std::string fallback = "en";
                    if (const auto* ls = doc.FindSection("Language")) {
                        const std::string c = NormalizeLangCode(ls->GetString("code"));
                        if (!c.empty() && c != "auto") code = c;
                        name = TrimCopy(ls->GetString("name"));
                        short_tag = TrimCopy(ls->GetString("short"));
                        const std::string fb = NormalizeLangCode(ls->GetString("fallback", "en"));
                        if (!fb.empty() && fb != "auto") fallback = fb;
                    }
                    if (code.empty() || code == "auto") continue;
                    if (name.empty()) name = GetLanguageNativeName(code, nullptr);
                    if (short_tag.empty()) short_tag = GetLanguageShortTag(code, nullptr);

                    ExternalUiLanguagePack pack;
                    pack.meta = {code, name, short_tag, fallback, TryParseBuiltinLang(code) != BuiltinLang::Count};
                    if (const auto* ui_sec = doc.FindSection("UI")) {
                        for (const auto& e : ui_sec->entries) {
                            const std::string k = UnescapeIniUiValue(e.key);
                            const std::string v = UnescapeIniUiValue(e.value);
                            if (!k.empty() && !v.empty()) {
                                // Prevent format-string crash in ImGui::Text(L(...), ...) from untrusted ui.<lang>.ini packs!
                                const std::string k_sig = ExtractPrintfSpecifiers(k.c_str());
                                const std::string v_sig = ExtractPrintfSpecifiers(v.c_str());
                                if (k_sig != v_sig || v_sig.find("<INVALID>") != std::string::npos) {
                                    continue;
                                }
                                pack.ui_strings[k] = v;
                            }
                        }
                    }
                    next->ui_packs.push_back(std::move(pack));
                }
            }

            // 2) Load optional _SPF\glossary.user.ini
            const std::filesystem::path gloss_path = root / "glossary.user.ini";
            if (std::filesystem::is_regular_file(gloss_path, ec) && !ec) {
                IniDocument gdoc;
                if (ParseIniFile(gloss_path.u8string(), gdoc)) {
                    for (const auto& sec : gdoc.sections) {
                        if (EqualsIgnoreCase(sec.name, "Glossary")) {
                            for (const auto& e : sec.entries) {
                                ExternalI18nData::UserConcept uc;
                                std::vector<std::string> all_terms;
                                std::string_view sv(e.value);
                                size_t pos = 0;
                                while (pos <= sv.size()) {
                                    const size_t bar = sv.find('|', pos);
                                    const std::string seg = TrimCopy(
                                        bar == std::string_view::npos ? sv.substr(pos) : sv.substr(pos, bar - pos));
                                    const size_t col = seg.find(':');
                                    if (col != std::string::npos) {
                                        const std::string lc = NormalizeLangCode(std::string_view(seg).substr(0, col));
                                        const std::string val_list = TrimCopy(std::string_view(seg).substr(col + 1));
                                        if (!lc.empty() && lc != "auto" && !val_list.empty()) {
                                            // Support comma-separated aliases within one language: en:Coat,Jacket
                                            const auto aliases = SplitTrimmed(val_list, ',');
                                            if (!aliases.empty()) {
                                                uc.by_lang[lc] = aliases.front();
                                                for (const auto& a : aliases) {
                                                    const std::string nk = NormalizeLookupKey(a);
                                                    if (!nk.empty()) all_terms.push_back(nk);
                                                }
                                            }
                                        }
                                    }
                                    if (bar == std::string_view::npos) break;
                                    pos = bar + 1;
                                }
                                if (!uc.by_lang.empty() && !all_terms.empty()) {
                                    const size_t idx = next->user_concepts.size();
                                    next->user_concepts.push_back(std::move(uc));
                                    for (const auto& tk : all_terms) {
                                        next->user_term_index[tk] = idx;
                                    }
                                }
                            }
                        } else if (StartsWithIgnoreCase(sec.name, "Override.") && sec.name.size() > 9) {
                            const std::string lc = NormalizeLangCode(std::string_view(sec.name).substr(9));
                            if (!lc.empty() && lc != "auto") {
                                auto& tbl = next->direct_overrides[lc];
                                for (const auto& e : sec.entries) {
                                    const std::string nk = NormalizeLookupKey(e.key);
                                    const std::string val = TrimCopy(e.value);
                                    if (!nk.empty() && !val.empty()) {
                                        tbl[nk] = val;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    std::lock_guard<std::mutex> lk(g_ext_i18n_mu);
    g_ext_i18n_snap = std::move(next);
}

std::shared_ptr<const ExternalI18nData> GetExternalI18nSnapshot() {
    std::lock_guard<std::mutex> lk(g_ext_i18n_mu);
    return g_ext_i18n_snap;
}

const char* TranslateUiText(
    std::string_view resolved_lang_code,
    const char* zh_text,
    const char* en_text,
    const ExternalI18nData* ext_snap) {
    if (!en_text) return zh_text ? zh_text : "";
    if (!zh_text) zh_text = en_text;

    std::string_view fallback_code = "en";
    if (ext_snap && !ext_snap->ui_packs.empty()) {
        const std::string_view en_sv(en_text);
        for (const auto& pack : ext_snap->ui_packs) {
            if (pack.meta.code == resolved_lang_code) {
                fallback_code = pack.meta.fallback;
                const auto it = pack.ui_strings.find(en_sv);
                if (it != pack.ui_strings.end() && !it->second.empty()) {
                    return it->second.c_str();
                }
                break;
            }
        }
    }

    if (resolved_lang_code == "zh") return zh_text;
    if (resolved_lang_code == "en") return en_text;

    const BuiltinLang bl = TryParseBuiltinLang(resolved_lang_code);
    if (bl != BuiltinLang::Count) {
        const auto& tbl = GetBuiltinUiMap();
        const auto it = tbl.find(std::string_view(en_text));
        if (it != tbl.end() && it->second != nullptr) {
            const UiTrRow* row = it->second;
            const char* res = nullptr;
            if (bl == BuiltinLang::ZhHant) res = row->zh_tw;
            else if (bl == BuiltinLang::Ja) res = row->ja;
            else if (bl == BuiltinLang::Ko) res = row->ko;
            else if (bl == BuiltinLang::Ru) res = row->ru;
            if (res && res[0] != '\0') return res;
        }
        return (bl == BuiltinLang::ZhHant) ? zh_text : en_text;
    }

    // Custom external language without entry for this key: honor its configured fallback!
    if (fallback_code == "zh") return zh_text;
    if (fallback_code != "en" && fallback_code != resolved_lang_code) {
        return TranslateUiText(fallback_code, zh_text, en_text, nullptr);
    }
    return en_text;
}

std::string_view DetectTextScript(std::string_view text) {
    bool has_han = false;
    bool has_kana = false;
    bool has_hangul = false;
    bool has_cyrillic = false;
    bool has_latin = false;
    for (size_t i = 0; i < text.size();) {
        const uint32_t cp = NextUtf8Codepoint(text, i);
        if ((cp >= 0x3040u && cp <= 0x30FFu) || (cp >= 0x31F0u && cp <= 0x31FFu)) {
            has_kana = true;
        } else if ((cp >= 0xAC00u && cp <= 0xD7AFu) || (cp >= 0x1100u && cp <= 0x11FFu) ||
                   (cp >= 0x3130u && cp <= 0x318Fu)) {
            has_hangul = true;
        } else if (cp >= 0x0400u && cp <= 0x04FFu) {
            has_cyrillic = true;
        } else if ((cp >= 0x4E00u && cp <= 0x9FFFu) || (cp >= 0x3400u && cp <= 0x4DBFu)) {
            has_han = true;
        } else if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
            has_latin = true;
        }
    }
    if (has_kana) return "ja";
    if (has_hangul) return "ko";
    if (has_cyrillic) return "ru";
    if (has_han) return "zh";
    if (has_latin) return "en";
    return {};
}

std::string TranslateRawModLabel(
    std::string_view raw_text,
    std::string_view target_lang_code,
    const ExternalI18nData* ext_snap,
    bool* out_was_auto_translated) {
    if (out_was_auto_translated) *out_was_auto_translated = false;
    if (raw_text.empty()) return {};

    const std::string target = NormalizeLangCode(target_lang_code);
    const std::string norm_raw = NormalizeLookupKey(raw_text);

    // Direct user override always wins even if source script matches target (lets users rename labels!)
    if (ext_snap) {
        if (const auto oit = ext_snap->direct_overrides.find(target); oit != ext_snap->direct_overrides.end()) {
            if (const auto tit = oit->second.find(norm_raw); tit != oit->second.end() && !tit->second.empty()) {
                if (out_was_auto_translated) *out_was_auto_translated = (tit->second != raw_text);
                return tit->second;
            }
        }
    }

    const std::string_view src_script = DetectTextScript(raw_text);
    if (src_script.empty()) return std::string(raw_text);
    // Already in target language? Keep untouched, EXCEPT Han script ("zh") targeting "zh":
    // Traditional Chinese and kanji-only Japanese also detect as "zh" and should still map to Simplified Chinese!
    if (src_script == target && target != "zh") return std::string(raw_text);

    std::string result;
    if (TryTranslateCompositeText(raw_text, target, ext_snap, result)) {
        if (out_was_auto_translated) *out_was_auto_translated = true;
        return result;
    }

    // For custom external languages (e.g. "es") with no user glossary hit, optionally try fallback ("en")
    if (ext_snap && TryParseBuiltinLang(target) == BuiltinLang::Count) {
        for (const auto& p : ext_snap->ui_packs) {
            if (p.meta.code == target && !p.meta.fallback.empty() && p.meta.fallback != target &&
                p.meta.fallback != src_script) {
                if (TryTranslateCompositeText(raw_text, p.meta.fallback, ext_snap, result)) {
                    if (out_was_auto_translated) *out_was_auto_translated = true;
                    return result;
                }
                break;
            }
        }
    }
    return std::string(raw_text);
}

std::string ResolveLocalizedModText(
    const std::string& primary,
    const LocalizedAlts* alts,
    std::string_view target_lang_code,
    bool auto_translate,
    const ExternalI18nData* ext_snap,
    bool* out_was_auto_translated) {
    if (out_was_auto_translated) *out_was_auto_translated = false;
    const std::string target = NormalizeLangCode(target_lang_code);

    // Tier 1: Explicit author / companion i18n pack entry for target language
    if (alts) {
        if (const std::string* hit = alts->Find(target); hit && !hit->empty()) {
            return *hit;
        }
    }

    if (!auto_translate || primary.empty()) {
        // If custom external language has a fallback alt (e.g. "en"), use it when primary is another script
        if (alts && ext_snap && TryParseBuiltinLang(target) == BuiltinLang::Count) {
            for (const auto& p : ext_snap->ui_packs) {
                if (p.meta.code == target && !p.meta.fallback.empty()) {
                    if (const std::string* fb = alts->Find(p.meta.fallback); fb && !fb->empty()) {
                        return *fb;
                    }
                    break;
                }
            }
        }
        return primary;
    }

    // Tier 2: Offline bidirectional glossary + templates + strict composite engine
    bool primary_auto = false;
    std::string translated = TranslateRawModLabel(primary, target, ext_snap, &primary_auto);
    if (primary_auto) {
        if (out_was_auto_translated) *out_was_auto_translated = true;
        return translated;
    }

    // Also try translating from any available explicit alt (e.g. an author wrote primary="星尘咏叹调" + name.en="Dress"
    // and player UI is Japanese -> "Dress" translates cleanly to "ドレス"!)
    if (alts) {
        for (const auto& kv : alts->entries) {
            if (kv.second.empty()) continue;
            bool alt_auto = false;
            std::string from_alt = TranslateRawModLabel(kv.second, target, ext_snap, &alt_auto);
            if (alt_auto) {
                if (out_was_auto_translated) *out_was_auto_translated = true;
                return from_alt;
            }
        }
        // Final graceful fallback for custom languages: prefer explicit fallback alt (e.g. en) over raw foreign script
        if (ext_snap && TryParseBuiltinLang(target) == BuiltinLang::Count) {
            for (const auto& p : ext_snap->ui_packs) {
                if (p.meta.code == target && !p.meta.fallback.empty()) {
                    if (const std::string* fb = alts->Find(p.meta.fallback); fb && !fb->empty()) {
                        return *fb;
                    }
                    break;
                }
            }
        }
    }

    return primary;
}

namespace {

bool ApplySingleModTranslationFile(ModProgram& prog, const std::filesystem::path& file_path, const std::string& lang_code) {
    IniDocument doc;
    if (!ParseIniFile(file_path.u8string(), doc)) return false;
    bool applied_any = false;
    if (const auto* ms = doc.FindSection("Mod")) {
        const std::string nm = TrimCopy(ms->GetString("name"));
        if (!nm.empty()) {
            prog.display_name_i18n.Set(lang_code, nm);
            applied_any = true;
        }
    }
    for (const auto& sec : doc.sections) {
        if (EqualsIgnoreCase(sec.name, "Mod")) continue;
        const std::string lbl = TrimCopy(sec.GetString("label"));
        const std::string desc = TrimCopy(sec.GetString("description"));

        for (auto& g : prog.toggle_groups) {
            if (!EqualsIgnoreCase(g.section_id, sec.name) && !EqualsIgnoreCase(g.group_id, sec.name)) continue;
            if (!lbl.empty()) { g.label_i18n.Set(lang_code, lbl); applied_any = true; }
            for (size_t si = 0; si < g.states.size(); ++si) {
                const std::string sl = TrimCopy(sec.GetString("state." + std::to_string(si) + ".label"));
                if (!sl.empty()) {
                    g.states[si].label_i18n.Set(lang_code, sl);
                    applied_any = true;
                }
            }
            if (g.param_index >= 0 && static_cast<size_t>(g.param_index) < prog.parameters.size() && !lbl.empty()) {
                prog.parameters[static_cast<size_t>(g.param_index)].label_i18n.Set(lang_code, lbl);
            }
        }
        for (auto& m : prog.morph_bindings) {
            if (!EqualsIgnoreCase(m.section_id, sec.name) && !EqualsIgnoreCase(m.channel, sec.name)) continue;
            if (!lbl.empty()) {
                m.label_i18n.Set(lang_code, lbl);
                applied_any = true;
                if (m.param_index >= 0 && static_cast<size_t>(m.param_index) < prog.parameters.size()) {
                    prog.parameters[static_cast<size_t>(m.param_index)].label_i18n.Set(lang_code, lbl);
                }
            }
        }
        for (auto& p : prog.parameters) {
            if (!EqualsIgnoreCase(p.section_id, sec.name) && !EqualsIgnoreCase(p.variable, sec.name)) continue;
            if (!lbl.empty()) { p.label_i18n.Set(lang_code, lbl); applied_any = true; }
            if (!desc.empty()) { p.description_i18n.Set(lang_code, desc); applied_any = true; }
        }
        for (auto& a : prog.animations) {
            if (!EqualsIgnoreCase(a.section_id, sec.name) && !EqualsIgnoreCase(a.id, sec.name)) continue;
            if (!lbl.empty()) { a.label_i18n.Set(lang_code, lbl); applied_any = true; }
        }
        for (auto& act : prog.actions) {
            if (!EqualsIgnoreCase(act.section_id, sec.name) && !EqualsIgnoreCase(act.id, sec.name)) continue;
            if (!lbl.empty()) { act.label_i18n.Set(lang_code, lbl); applied_any = true; }
        }
        for (auto& at : prog.attachments) {
            if (!EqualsIgnoreCase(at.section_id, sec.name) && !EqualsIgnoreCase(at.id, sec.name)) continue;
            if (!lbl.empty()) { at.label_i18n.Set(lang_code, lbl); applied_any = true; }
        }
        for (auto& u : prog.ui_nodes) {
            if (!EqualsIgnoreCase(u.section_id, sec.name)) continue;
            if (!lbl.empty()) { u.label_i18n.Set(lang_code, lbl); applied_any = true; }
        }
    }
    return applied_any;
}

} // namespace

ExternalModI18nIndex BuildExternalModTranslationIndex(const std::string& data_root_dir) {
    ExternalModI18nIndex idx;
    if (data_root_dir.empty()) return idx;
    std::error_code ec;
    std::filesystem::path root;
    if (!Utf8ToPathSafe(data_root_dir, root)) return idx;
    const std::filesystem::path i18n_dir = root / "i18n";
    if (!std::filesystem::is_directory(i18n_dir, ec) || ec) return idx;
    for (const auto& de : std::filesystem::directory_iterator(i18n_dir, ec)) {
        if (ec) break;
        if (!de.is_regular_file(ec) || ec) continue;
        const std::string fn = de.path().filename().u8string();
        if (fn.size() <= 6) continue;
        const std::string low_fn = ToLowerAscii(fn);
        if (low_fn.compare(low_fn.size() - 4, 4, ".ini") != 0) continue;
        if (low_fn.rfind("ui.", 0) == 0) continue; // UI chrome pack, not a per-mod translation file
        const std::string_view stem(fn.data(), fn.size() - 4);
        const size_t dot = stem.rfind('.');
        if (dot == std::string_view::npos || dot == 0 || dot + 1 >= stem.size()) continue;
        const std::string lc = NormalizeLangCode(stem.substr(dot + 1));
        if (lc.empty() || lc == "auto") continue;
        const std::string low_mod = ToLowerAscii(stem.substr(0, dot));
        if (low_mod.empty()) continue;
        idx.by_mod_id[low_mod].emplace_back(lc, de.path().u8string());
    }
    return idx;
}

size_t ApplyExternalModTranslations(
    ModProgram& prog,
    const std::string& data_root_dir,
    const ExternalModI18nIndex* prebuilt_index) {
    size_t applied_files = 0;
    std::error_code ec;

    // 1) Mod-local <mod_dir>\lang\<lang>.ini
    if (!prog.mod_dir.empty()) {
        std::filesystem::path mdir;
        if (Utf8ToPathSafe(prog.mod_dir, mdir)) {
            const std::filesystem::path lang_dir = mdir / "lang";
            if (std::filesystem::is_directory(lang_dir, ec) && !ec) {
                std::vector<std::filesystem::path> lang_files;
                for (const auto& de : std::filesystem::directory_iterator(lang_dir, ec)) {
                    if (ec) break;
                    if (!de.is_regular_file(ec) || ec) continue;
                    lang_files.push_back(de.path());
                }
                std::sort(lang_files.begin(), lang_files.end());
                for (const auto& fpath : lang_files) {
                    const std::string fn = fpath.filename().u8string();
                    if (fn.size() <= 4 || !EqualsIgnoreCase(std::string_view(fn).substr(fn.size() - 4), ".ini")) continue;
                    const std::string lc = NormalizeLangCode(std::string_view(fn).substr(0, fn.size() - 4));
                    if (lc.empty() || lc == "auto") continue;
                    if (ApplySingleModTranslationFile(prog, fpath, lc)) ++applied_files;
                }
            }
        }
    }

    // 2) Central user override _SPF\i18n\<mod_id>.<lang>.ini (higher priority than mod-local)
    if (!prog.mod_id.empty()) {
        if (prebuilt_index) {
            const std::string low_id = ToLowerAscii(prog.mod_id);
            if (auto it = prebuilt_index->by_mod_id.find(low_id); it != prebuilt_index->by_mod_id.end()) {
                for (const auto& [lc, utf8_path] : it->second) {
                    std::filesystem::path p;
                    if (Utf8ToPathSafe(utf8_path, p) && ApplySingleModTranslationFile(prog, p, lc)) {
                        ++applied_files;
                    }
                }
            }
        } else if (!data_root_dir.empty()) {
            std::filesystem::path root;
            if (Utf8ToPathSafe(data_root_dir, root)) {
                const std::filesystem::path i18n_dir = root / "i18n";
                if (std::filesystem::is_directory(i18n_dir, ec) && !ec) {
                    const std::string pref = ToLowerAscii(prog.mod_id) + ".";
                    for (const auto& de : std::filesystem::directory_iterator(i18n_dir, ec)) {
                        if (ec) break;
                        if (!de.is_regular_file(ec) || ec) continue;
                        const std::string fn = de.path().filename().u8string();
                        const std::string low_fn = ToLowerAscii(fn);
                        if (low_fn.size() <= pref.size() + 4 || low_fn.rfind(pref, 0) != 0) continue;
                        if (low_fn.compare(low_fn.size() - 4, 4, ".ini") != 0) continue;
                        const std::string lc = NormalizeLangCode(
                            std::string_view(fn).substr(pref.size(), fn.size() - pref.size() - 4));
                        if (lc.empty() || lc == "auto") continue;
                        if (ApplySingleModTranslationFile(prog, de.path(), lc)) ++applied_files;
                    }
                }
            }
        }
    }

    return applied_files;
}

bool ValidateBuiltinUiFormatSpecifiers(std::string* out_error) {
    for (const auto& row : kBuiltinUiTable) {
        const std::string en_sig = ExtractPrintfSpecifiers(row.en);
        const std::pair<const char*, const char*> checks[] = {
            {"zh-tw", row.zh_tw},
            {"ja", row.ja},
            {"ko", row.ko},
            {"ru", row.ru},
        };
        for (const auto& [lc, txt] : checks) {
            if (!txt || txt[0] == '\0') {
                if (out_error) *out_error = std::string("Empty translation for [") + lc + "] key: " + row.en;
                return false;
            }
            const std::string got = ExtractPrintfSpecifiers(txt);
            if (got != en_sig) {
                if (out_error) {
                    *out_error = std::string("Format specifier mismatch for [") + lc + "] key='" + row.en +
                                 "' expected='" + en_sig + "' got='" + got + "'";
                }
                return false;
            }
        }
    }
    return true;
}

} // namespace spf
