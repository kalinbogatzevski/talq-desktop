#pragma once
#include <QString>
#include <QObject>

// Per-codename one-line explanation, shared by the MainWindow codename pill
// tooltip, the Settings version-line tooltip, and the Settings About credit so the
// three can never drift. Keyed on TALQ_VERSION_NAME; unknown/future names fall back
// to a neutral label rather than a wrong story.
inline QString codenameBlurb(const QString &verName)
{
    if (verName.isEmpty()) return QString();
    if (verName == QStringLiteral("Surva"))
        return QObject::tr("Codename \"%1\" — Surva (Сурва), the Bulgarian New Year greeting. "
            "On 1 January children go from house to house with a survachka, a cornel "
            "branch decorated with popcorn, dried fruit and coloured wool, and tap "
            "everyone on the back with it, wishing them health and a good year: "
            "\"Surva, surva godina!\" A name for the first release of 2027, in which "
            "TalQ too can visit more than one house: several servers, one app.").arg(verName);
    if (verName == QStringLiteral("Koleda"))
        return QObject::tr("Codename \"%1\" — Koleda (Коледа), Bulgarian Christmas, "
            "25 December. In the night before it the koledari, the carol singers, go "
            "from house to house and sing for health and a good year, and are thanked "
            "with ring-shaped bread.").arg(verName);
    if (verName == QStringLiteral("S Levski Do Kraia"))
        return QObject::tr("Codename \"%1\" — С Левски до края, \"with Levski to the "
            "end\", for PFC Levski Sofia, \"Sinite\" (the Blues), the maintainer's club. "
            "Named on the evening of 15 December 2026, when Levski put Ludogorets out of "
            "the Bulgarian Cup at the Georgi Asparuhov: 2–1 after extra time, with a "
            "goal disallowed in the 90th minute and captain Kristian Dimitrov scoring the "
            "winner in the 112th.").arg(verName);
    if (verName == QStringLiteral("Ignazhden"))
        return QObject::tr("Codename \"%1\" — Ignazhden (Игнажден), 20 December, St "
            "Ignatius' day, when the Christmas season begins in Bulgarian tradition. The "
            "first visitor of the day, the polazhenik, is said to bring the house its "
            "luck for the coming year.").arg(verName);
    if (verName == QStringLiteral("July Morning"))
        return QObject::tr("Codename \"%1\" — the Bulgarian tradition of driving "
            "east to the Black Sea cliffs on the night of 30 June and staying "
            "awake to greet the first sunrise of 1 July together; a 1980s-"
            "counterculture ritual carried by Uriah Heep's 1971 song, sung at the "
            "clifftop of Kamen Bryag. A name about renewal and a fresh start at "
            "first light — for the release that made calls finally feel clean "
            "(echo cancellation on speakers, and a wave of call-reliability "
            "fixes).").arg(verName);
    if (verName == QStringLiteral("Enyov Day"))
        return QObject::tr("Codename \"%1\" — Enyovden (Еньовден), the "
            "Bulgarian Midsummer, 24 June: the summer solstice, when the sun is at "
            "its peak and begins its turn toward winter, and the feast of St John "
            "the Baptist. Above all the herbalists' day — healing herbs gathered "
            "at dawn are at their most potent (the legendary \"77 and a half\": 77 "
            "for 77 ailments, and a half for the one only a few healers know). "
            "Fitting for a release about healing what was broken.").arg(verName);
    if (verName == QStringLiteral("Bafana Bafana"))
        return QObject::tr("Codename \"%1\" — \"the boys\", the nickname of South "
            "Africa's national football team. On 24 June 2026 they won 1–0 (a Thapelo "
            "Maseko strike) to finish their group and reach a World Cup knockout round "
            "for the first time in their history — through to the last 32 in their "
            "fourth finals, having never before made it out of the group. A nod home: "
            "the team and the company that builds TalQ both come from South "
            "Africa.").arg(verName);
    if (verName == QStringLiteral("Deep Thought"))
        return QObject::tr("Codename \"%1\" — the supercomputer from The "
            "Hitchhiker's Guide to the Galaxy that computed 42, the Answer to "
            "Life, the Universe and Everything (a nod to version 0.42).").arg(verName);
    if (verName == QStringLiteral("Magrathea"))
        return QObject::tr("Codename \"%1\" — the legendary planet-building world "
            "from The Hitchhiker's Guide to the Galaxy, where bespoke luxury "
            "planets are made to order.").arg(verName);
    if (verName == QStringLiteral("Slartibartfast"))
        return QObject::tr("Codename \"%1\" — the Hitchhiker's Guide planetary "
            "coastline designer who won an award for the fjords of Norway and "
            "liked to sign his name in the crinkly bits; a maker who sweats the "
            "fine detail.").arg(verName);
    if (verName == QStringLiteral("Botev"))
        return QObject::tr("Codename \"%1\" — Hristo Botev, the poet-revolutionary "
            "honoured on Bulgaria's Heroes' Day (2 June).").arg(verName);
    if (verName == QStringLiteral("Margaritka"))
        return QObject::tr("Codename \"%1\" — the daisy (margaritka), for "
            "Bulgaria's Children's Day (1 June).").arg(verName);
    if (verName == QStringLiteral("Aprilsko Vastanie")
        || verName == QStringLiteral("Panagyurishte")
        || verName == QStringLiteral("Koprivshtitsa"))
        return QObject::tr("Codename \"%1\" — Bulgaria's April Uprising of 1876, "
            "150th anniversary (2026).").arg(verName);
    if (verName == QStringLiteral("Ravnodenstvie"))
        return QObject::tr("Codename \"%1\" — Равноденствие, the equinox: literally "
            "\"equal day\", when day and night come close to the same length all "
            "over the Earth. The September equinox of 2026 fell at 00:05 UTC on 23 "
            "September — 03:05 in Sofia, 02:05 in Johannesburg. That same instant is "
            "the astronomical start of autumn in Bulgaria and of spring in South "
            "Africa, the two countries TalQ calls home: one moment, two seasons. The "
            "stable release that follows it brings the 0.73.x work to everyone, and "
            "lets you copy a picture straight out of the chat.").arg(verName);
    if (verName == QStringLiteral("Buditeli"))
        return QObject::tr("Codename \"%1\" — Будители, the National Revival "
            "Leaders: the writers, teachers and fighters for freedom — Paisiy "
            "Hilendarski, Neofit Bozveli, Vasil Levski and Hristo Botev among "
            "them — whom Bulgaria honours on 1 November. The day was first "
            "marked in Plovdiv in 1909. In 1922 Stoyan Omarchevski, education "
            "minister in Aleksandar Stamboliyski's government (the same pair who "
            "moved the school year to 15 September), proposed it as a national "
            "day, and it became an official holiday by a royal decree of 1923. "
            "It was abolished in 1945 and restored in 1992. A name over a "
            "release about words being passed on intact: code that wraps "
            "instead of running off the page, and copies out exactly as it was "
            "written.").arg(verName);
    if (verName == QStringLiteral("Vsi Svetii"))
        return QObject::tr("Codename \"%1\" — Вси светии, All Saints: the day the "
            "Church remembers every saint, the famous and the unknown alike. The "
            "Western church keeps it on 1 November, and the evening before it, "
            "31 October, is All Hallows' Eve, the night that gave Halloween its "
            "name; the Orthodox church keeps its own All Saints on the first Sunday "
            "after Pentecost. A name over a release that shows what is behind a "
            "link before you click it, and that gives the incoming sound more room "
            "to ride out a bad stretch of the connection.").arg(verName);
    if (verName == QStringLiteral("ONE"))
        return QObject::tr("Codename \"%1\" — Metallica's \"One\", from ...And Justice "
            "for All (1988): the band's first music video and, in 1990, its first "
            "Grammy. A name for the first official TalQ: one app for everyone, "
            "with each organisation's own look.").arg(verName);
    if (verName == QStringLiteral("1984"))
        return QObject::tr("Codename \"%1\" — George Orwell's Nineteen "
            "Eighty-Four: the 1949 story of Winston Smith, and the film made in the "
            "year itself, with John Hurt as Winston and Richard Burton, in his last "
            "screen role, as O'Brien. In Oceania, Big Brother hears everything. "
            "TalQ settles for hearing everyone in the call: people who join with "
            "sound only are now heard.").arg(verName);
    if (verName == QStringLiteral("Andreevden"))
        return QObject::tr("Codename \"%1\" — Андреевден, St Andrew's Day, 30 "
            "November. Bulgarian folk tradition also calls it Mechkinden, Bear Day: "
            "in the best-known tale the saint harnessed a bear to his plough after "
            "it ate his ox. From this day on, the day is said to grow by one millet "
            "grain a day. A name over a release that grows TalQ by many small "
            "grains, and puts it on your phone.").arg(verName);
    if (verName == QStringLiteral("Arhangelovden"))
        return QObject::tr("Codename \"%1\" — Архангелов ден, 8 November: the "
            "Church's feast of the Archangel Michael and the other heavenly powers, "
            "the second biggest autumn feast in Bulgarian folk tradition after "
            "Dimitrovden, and the name day of everyone called Angel, Angelina, "
            "Archangel or Gavril. A name over a release that keeps watch "
            "over the signal the echo canceller depends on, and starts it again if "
            "it ever falls silent.").arg(verName);
    if (verName == QStringLiteral("Nezavisimost"))
        return QObject::tr("Codename \"%1\" — Независимост, the Declaration of "
            "Independence of Bulgaria, 22 September 1908. The date is the Old "
            "Style one: Bulgaria kept the Julian calendar until 1916, so the same "
            "day fell on 5 October in the Gregorian calendar, and the holiday "
            "still keeps the 22nd. Thirty years after the Treaty of Berlin, "
            "Bulgaria was still an autonomous, tributary principality under the "
            "Ottoman Sultan's suzerainty. The Young Turk revolution of July 1908 unsettled "
            "the empire; after a railway strike in early September Bulgaria kept "
            "the stretch of the Oriental Railway that ran through its territory; "
            "and on the 22nd, in the church of the Holy Forty Martyrs at Veliko "
            "Tarnovo — the medieval capital of the Bulgarian tsars, whose tombs "
            "the church holds — Prince Ferdinand read the manifesto, drafted on "
            "the royal train the evening before, that proclaimed a free and "
            "independent state, and took the title of Tsar. The Ottoman Empire "
            "recognised it in April 1909; the price was settled in money, with "
            "Russia writing off part of the war indemnity Turkey still owed it "
            "and Bulgaria taking on a long debt to Russia in return. Ден на "
            "Независимостта is an official public holiday.").arg(verName);
    if (verName == QStringLiteral("First School Day"))
        return QObject::tr("Codename \"%1\" — Първи учебен ден, 15 September, "
            "when the first bell rings and the school year opens: the ceremonial "
            "assembly, the flowers, the meeting with the class teacher, and the "
            "families who come mainly for the first-graders. The date is not the "
            "obvious one. Bulgarian schools went back on 1 September until 1921, "
            "when Aleksandar Stamboliyski's agrarian government moved the opening "
            "two weeks later on the proposal of his education minister, Stoyan "
            "Omarchevski. The reason was practical rather than ceremonial: it left "
            "children two more weeks in the autumn to help bring in the harvest, in "
            "an economy that was overwhelmingly agrarian. The harvest reason is "
            "long gone and the date stayed anyway — a hundred years on, the bell "
            "still rings on the 15th. A fitting name for a release about things "
            "decided for conditions that no longer exist, and about getting TalQ "
            "through to desks shut behind a locked-down office network.").arg(verName);
    if (verName == QStringLiteral("Slivnitsa"))
        return QObject::tr("Codename \"%1\" — Сливница, "
            "5–7 November 1885, the battle that defended the Unification two "
            "months after it was declared. Serbia attacked expecting a walkover: "
            "Russia had recalled every senior Russian officer from the Bulgarian "
            "army in protest at the Unification, so the units that met them were "
            "led by captains and lieutenants — it is remembered as the war of "
            "the captains against the generals. The army was massed on the "
            "Ottoman frontier in the south, the wrong end of the country; it "
            "marched the length of Bulgaria to the ridge at Slivnitsa, some "
            "arriving straight into the line. They held for three days under "
            "Danail Nikolaev, then counter-attacked, took Pirot, and were still "
            "advancing when Austria-Hungary intervened to stop them short of "
            "Belgrade. The Treaty of Bucharest moved not one border — which "
            "was the whole point: the Unification stood. A name over the release "
            "that makes the previous line's work stable, and over a run of "
            "fixes for things that had been quietly wrong for a long time.").arg(verName);
    if (verName == QStringLiteral("Saedinenie"))
        return QObject::tr("Codename \"%1\" — Съединение, the Unification of "
            "Bulgaria, 6 September 1885. The Treaty of Berlin had cut the country "
            "in two seven years earlier: the Principality north of the Balkan "
            "range, and Eastern Rumelia south of it, left under Ottoman "
            "suzerainty. The Bulgarian Secret Central Revolutionary Committee, "
            "led by Zahari Stoyanov, spent 1885 preparing to undo that. It began "
            "in the village of Golyamo Konare — renamed Saedinenie afterwards, "
            "and still called that today. On 6 September the militia entered "
            "Plovdiv under Danail Nikolaev, deposed Governor-General Gavril "
            "Krastevich without a shot fired, and proclaimed the two halves one "
            "country; Prince Alexander I accepted it rather than disown them. "
            "Serbia declared war that November expecting an easy border "
            "adjustment, and lost at Slivnitsa to an army whose senior Russian "
            "officers had been withdrawn — it is remembered as the war of the "
            "captains against the generals. \"Съединението прави силата\", "
            "unity makes strength, has been on the coat of arms ever since. A "
            "name over the release line that put things back together: a reply "
            "now leads back to what it answers, and editing a message no longer "
            "severs it from the way it was written.").arg(verName);
    if (verName == QStringLiteral("Blue Fiesta Week 4 Re-match"))
        return QObject::tr("Codename \"%1\" — the return leg, away in Athens on "
            "25 August 2026, of the play-off tie that \"Blue Fiesta Week 4\" was "
            "named for: the last gate before the Champions League proper, for "
            "PFC Levski Sofia, \"Sinite\" (the Blues), the maintainer's club. "
            "The name was deliberately reused rather than replaced, because the "
            "fixture was the same one — and it then carried three release lines, "
            "which is unusual and also the point: 0.65.x brought the Talk 24 work "
            "(conversation tags, presets and voice rooms, breakout rooms, topics "
            "you follow across every conversation, poll drafts), 0.67.x added the "
            "caller screen-pop that ties the phone on your desk to the customer "
            "on your screen, and 0.68.x promoted all of it to stable. A long tie, "
            "and a long line.").arg(verName);
    if (verName == QStringLiteral("Blue Fiesta Week 4"))
        return QObject::tr("Codename \"%1\" — week four of the blue celebration "
            "for PFC Levski Sofia, \"Sinite\" (the Blues), the maintainer's club: "
            "the PLAY-OFF round of the 2026–27 UEFA Champions League, the last "
            "gate before the league phase, reached by winning through the "
            "qualifying rounds that \"Blue Fiesta\" and weeks two and three were "
            "named for. Twenty years earlier, in 2006–07, Levski became the first "
            "Bulgarian club ever to reach the Champions League group stage, drawn "
            "with Barcelona, Chelsea and Werder Bremen. A name over the release "
            "that stopped guessing about echo and went and measured it — proving "
            "the cancellation does its job, and closing the ways it could quietly "
            "stop doing it — and then over the pass that made every theme meet "
            "the contrast standard rather than nearly meet it.").arg(verName);
    if (verName == QStringLiteral("Blue Fiesta Week 3"))
        return QObject::tr("Codename \"%1\" — week three of the blue celebration "
            "for PFC Levski Sofia, \"Sinite\" (the Blues), the maintainer's club: "
            "the THIRD qualifying round of the 2026–27 UEFA Champions League, and a "
            "1–0 win over Kazakh champions Kairat at a packed Georgi Asparuhov on "
            "4 August — Serginho settling it in the second minute of stoppage time, "
            "a low shot deflected past Anarbekov with the game all but gone. The "
            "return is played not in Almaty but in Turkistan, 830 km west, after "
            "UEFA allowed Kairat to move it when their Central Stadium was given "
            "over to a concert. Twenty years earlier, in 2006–07, Levski became the "
            "first Bulgarian club ever to reach the Champions League group stage, "
            "drawn with Barcelona, Chelsea and Werder Bremen. A name over the "
            "release that went looking for what leaks: every video hand-off now "
            "bounded, what teardown forgot now freed, and the places the interface "
            "rendered wrong put right.").arg(verName);
    if (verName == QStringLiteral("Blue Fiesta Week 2"))
        return QObject::tr("Codename \"%1\" — week two of the blue celebration for "
            "PFC Levski Sofia, \"Sinite\" (the Blues), the maintainer's club: the "
            "SECOND qualifying round of the 2026–27 UEFA Champions League, reached "
            "as Bulgarian champions by putting out Bosnian champions Borac Banja "
            "Luka 5–1 on aggregate, and drawn against Romanian champions "
            "Universitatea Craiova — Kristian Dimitrov's eighth-minute goal "
            "settling the first leg in Sofia. Twenty years earlier, in 2006–07, "
            "Levski became the first Bulgarian club ever to reach the Champions "
            "League group stage, drawn with Barcelona, Chelsea and Werder Bremen. "
            "A name about momentum carried forward, over the release line that "
            "made video lighter on older and lower-powered computers and steadied "
            "screen sharing.").arg(verName);
    if (verName == QStringLiteral("Blue Fiesta"))
        return QObject::tr("Codename \"%1\" — for PFC Levski Sofia, \"Sinite\" (the "
            "Blues), the maintainer's club, and the blue celebration of its fans as "
            "Levski opens a new UEFA Champions League qualifying campaign. In 2006–07 "
            "Levski became the first Bulgarian club ever to reach the Champions "
            "League group stage, drawn with Barcelona, Chelsea and Werder Bremen. A "
            "fitting flag over the release that hardened calls and screen "
            "sharing.").arg(verName);
    return QObject::tr("Codename \"%1\".").arg(verName);
}
