// 高铁订票程序的设计与并发抢票测试
// macOS:   clang++ -std=c++17 -O2 -pthread railtest.cpp -o rail
// Windows: cl /std:c++17 /EHsc /utf-8 /O2 /Fe:rail.exe railtest.cpp
// MinGW:   g++ -std=c++17 -O2 -pthread railtest.cpp -o rail.exe
// 默认进入交互界面。--demo 运行售票验票示例，--bench 测速，--segments 核验分段售票。
#include <algorithm>
#include <array>
#include <csignal>
#include <cstdio>
#include <iterator>
#include <memory>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <set>
#include <sstream>
#include <atomic>
#include <chrono>
#include <future>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <conio.h>
#else
#include <poll.h>
#include <fcntl.h>
#include <sys/file.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#endif

using namespace std;

// 一、列车、乘客、车票与座位

// 正式实验及交互式抢票共用同一组参数。手动购票另用小样例。
constexpr int testSeats = 576;
constexpr int testPassengers = 10000;

struct Stop {
    std::string name;
    int arrival;      // 距当天 00:00 的分钟数
    int departure;
};

struct Passenger {
    int id = 0;
    std::string name;
    std::string identity;
    std::string phone;
    std::vector<std::pair<std::string, int>> tickets;  // 每张手动购票记录的车次和票号
    std::mutex ticketLock;  // 同一乘客可以同时购买不同车次的车票
};

struct Ticket {
    int number;
    std::string train;
    int passengerId;
    std::string passengerName;
    int seat;  // 内部下标从 0 开始，票面座位号从 1 开始。
    int from;
    int to;
    int departure;
    int arrival;
    int boardedAt = -1;
    bool conflict = false;
};

struct Seat {
    std::string train;
    std::vector<int> occupied;  // 下标 k 表示从第 k 站到第 k+1 站，0 表示空闲。
};

struct Booking {
    int ticketNumber;  // 0 表示没有买到票
    int seatNumber;    // 成功时从 1 开始编号
};

// 正常座位表和无锁测试表共用相同的顺序查找逻辑。
template<class SeatType>
inline int findSeat(const std::vector<SeatType>& seats, int from, int to, int selected = 0) {
    if (seats.empty() || from < 0 || to <= from ||
        to > static_cast<int>(seats.front().occupied.size())) return -1;
    int seatCount = static_cast<int>(seats.size());
    if (selected < 0 || selected > seatCount) return -1;
    int first = selected == 0 ? 0 : selected - 1;
    int end = selected == 0 ? seatCount : selected;
    for (int i = first; i < end; ++i) {
        int segment = from;
        // 如果遇到已占用的区段，就检查下一个座位。
        while (segment < to && seats[i].occupied[segment] == 0) {
            ++segment;
        }
        if (segment == to) return i;
    }
    return -1;
}

class Train {
public:
    Train(std::string trainNumber, std::vector<Stop> route, int seatCount)
        : number(std::move(trainNumber)), stops(std::move(route)) {
        if (stops.size() < 2 || seatCount <= 0) {
            throw std::invalid_argument("车站或座位数量无效");
        }
        seats.assign(seatCount, Seat{number, std::vector<int>(stops.size() - 1, 0)});
        for (int i = 0; i + 1 < static_cast<int>(stops.size()); ++i) {
            edges.push_back({i, i + 1});
        }
    }

    void showRoute() const {
        std::cout << number << " 线路";
        for (const auto& edge : edges) {
            std::cout << "  " << stops[edge.first].name << " → " << stops[edge.second].name;
        }
        std::cout << '\n';
    }

    // 可选座位只用于界面显示。出票时必须在锁内重新检查。
    std::vector<int> availableSeats(int from, int to) const {
        std::lock_guard<std::mutex> lock(bookingLock);
        std::vector<int> result;
        for (int number = 1; number <= static_cast<int>(seats.size()); ++number) {
            if (findSeat(seats, from, to, number) >= 0) result.push_back(number);
        }
        return result;
    }

    // 并发测试在开抢前复制区段状态，已有占用不能再次售出。
    std::vector<Seat> copySeats() const {
        std::lock_guard<std::mutex> lock(bookingLock);
        return seats;
    }

    // 指定票面座位号时只检查该座位，0 表示按顺序自动分配。
    Booking sell(Passenger& passenger, int from, int to, int selected = 0) {
        std::lock_guard<std::mutex> lock(bookingLock);
        int seat = findSeat(seats, from, to, selected);
        if (seat < 0) return {0, 0};

        int id = saveTicket(passenger, seat, from, to);
        for (int k = from; k < to; ++k) {
            seats[seat].occupied[k] = id;
        }
        return {id, seat + 1};
    }

    // 验票时间采用模拟列车当日的时刻，允许到站时上车，发车时停止。
    std::string checkIn(int id, int passengerId, const std::string& station, int time) {
        std::lock_guard<std::mutex> lock(bookingLock);
        if (id <= 0 || id > static_cast<int>(tickets.size())) return "车票不存在";
        Ticket& ticket = tickets[id - 1];
        const Stop& stop = stops[ticket.from];
        if (ticket.passengerId != passengerId) return "乘客与车票不符";
        if (ticket.conflict) return "同座区段冲突，请核对车票";
        if (ticket.boardedAt >= 0) return "车票已使用";
        if (station != stop.name) return "上车站不符";
        if (time < stop.arrival) return "列车尚未到站";
        if (time >= ticket.departure) return "列车已发车";
        if (seats[ticket.seat].occupied[ticket.from] != id) return "座位与车票不符";
        for (const Ticket& other : tickets)
            if (other.seat == ticket.seat && isOnboard(other, time)) return "座位已有乘客";
        ticket.boardedAt = time;
        return "";
    }

    bool board(int ticketNumber, const Passenger& passenger,
               const std::string& station, int time) {
        return checkIn(ticketNumber, passenger.id, station, time).empty();
    }

    // 返回快照，让终端在锁外显示。座位号从 1 开始。
    std::vector<Ticket> records(int seatNumber = 0) const {
        std::lock_guard<std::mutex> lock(bookingLock);
        if (seatNumber == 0) return tickets;
        std::vector<Ticket> result;
        if (seatNumber < 1 || seatNumber > capacity()) return result;
        // 按票查而不是只读座位数组。关锁时同一格可能对应多名乘客。
        for (const Ticket& t : tickets)
            if (t.seat+1 == seatNumber) result.push_back(t);
        stable_sort(result.begin(), result.end(), [](const Ticket& a, const Ticket& b) {
            return a.from < b.from;
        });
        return result;
    }

    // 仅在各工作线程结束后、或启动读取存档时调用。保留每一张票，重叠双方都标记。
    void recordIssued(int person, const string& name, int seat, int from, int to, int boarded = -1) {
        lock_guard<mutex> guard(bookingLock);
        if (seat < 0 || seat >= capacity() || from < 0 || from >= to || to >= int(stops.size()) ||
            person <= 0 || (boarded != -1 && (boarded < stops[from].arrival || boarded >= stops[from].departure)))
            throw runtime_error("车票记录无效");
        int id = int(tickets.size()) + 1;
        tickets.push_back({id, number, person, name, seat, from, to,
                           stops[from].departure, stops[to].arrival, boarded});
        for (int k = from; k < to; ++k) {
            int& first = seats[seat].occupied[k];
            if (!first) first = id;
            else {
                tickets[first-1].conflict = true;
                tickets.back().conflict = true;
            }
        }
    }

    int capacity() const { return static_cast<int>(seats.size()); }

    static bool isOnboard(const Ticket& ticket, int time) {
        return ticket.boardedAt >= 0 && ticket.boardedAt <= time && time < ticket.arrival;
    }

    std::string positionAt(int time) const {
        if (time < stops.front().arrival) return "未到始发站";
        for (const auto& edge : edges) {
            const Stop& from = stops[edge.first];
            const Stop& to = stops[edge.second];
            if (time < from.departure) return from.name;
            if (time < to.arrival) return from.name + " → " + to.name;
        }
        return "已到终点 " + stops.back().name;
    }

    void showAt(int time) const {
        std::lock_guard<std::mutex> lock(bookingLock);
        std::cout << std::setfill('0') << std::setw(2) << time / 60 << ':'
                  << std::setw(2) << time % 60 << "  " << number << "  "
                  << positionAt(time) << "  车上乘客";
        bool found = false;
        for (const Ticket& ticket : tickets) {
            if (isOnboard(ticket, time)) {
                std::cout << "  " << ticket.passengerName << "/座位 " << ticket.seat + 1;
                found = true;
            }
        }
        if (!found) std::cout << "（空）";
        std::cout << '\n';
    }

private:
    // 调用时已持有本车的锁。再锁定该乘客的列表，始终按车次、乘客的顺序加锁。
    int saveTicket(Passenger& passenger, int seat, int from, int to) {
        int id = static_cast<int>(tickets.size()) + 1;
        tickets.push_back({id, number, passenger.id, passenger.name, seat, from, to,
                           stops[from].departure, stops[to].arrival});
        try {
            std::lock_guard<std::mutex> guard(passenger.ticketLock);
            passenger.tickets.push_back({number, id});
        } catch (...) {
            // 乘客列表写入失败时，撤销本次车票记录，座位尚未写入。
            tickets.pop_back();
            throw;
        }
        return id;
    }

    std::string number;
    std::vector<Stop> stops;
    std::vector<std::pair<int, int>> edges;
    std::vector<Seat> seats;
    std::vector<Ticket> tickets;
    mutable std::mutex bookingLock;  // 每趟列车独立管理座位和车票。
};

inline void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Trip {
    int from;
    int to;
};

// 两种模式只在开抢前同步一次。每个工作线程按自己的进度处理一段请求。
template<class Process>
double runWorkers(int threads, int count, Process process) {
    std::atomic<int> ready{0};
    std::vector<std::future<void>> workers;
    workers.reserve(threads);
    std::promise<void> signal;
    auto start = signal.get_future().share();
    for (int t = 0; t < threads; ++t) {
        workers.push_back(std::async(std::launch::async, [&, t, start] {
            int first = t * count / threads;
            int last = (t + 1) * count / threads;
            ++ready;
            start.get();
            for (int i = first; i < last; ++i) {
                process(i);
            }
        }));
    }
    // 全部线程就绪后统一开始，计时不含生成数据和核对结果。
    while (ready.load() < threads) std::this_thread::yield();
    auto begin = std::chrono::steady_clock::now();
    signal.set_value();
    for (auto& worker : workers) worker.get();
    auto end = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(end - begin).count();
}

// 一个请求对应一名乘客和一个返回结果。各线程只写自己分到的部分。
inline double runRequests(Train& train, int threads, const std::vector<Trip>& trips,
                   std::vector<Booking>& replies, int firstUser = 1) {
    int count = static_cast<int>(trips.size());
    std::vector<Passenger> passengers(count);
    for (int i = 0; i < count; ++i) {
        passengers[i].id = firstUser + i;
        passengers[i].name = "用户" + to_string(passengers[i].id);
    }
    return runWorkers(threads, count, [&](int i) {
        replies[i] = train.sell(passengers[i], trips[i].from, trips[i].to);
    });
}

struct Counts {
    int sold = 0;
    int oversold = 0;
    std::vector<int> used;
    int reused = 0;
    // 用户编号从 1 开始。0 表示没有与该用户关联的另一张票。
    std::vector<int> conflictWith;
    std::vector<int> sharedWith;
};

// 按每个座位的各个区段独立核验出票结果。
inline Counts checkSales(int seats, const std::vector<Trip>& trips,
                  const std::vector<Booking>& replies, int existingTickets, int segments,
                  const vector<Seat>* initial = nullptr) {
    Counts result;
    require(trips.size() == replies.size(), "请求与返回结果数量不符");
    result.conflictWith.resize(replies.size());
    result.sharedWith.resize(replies.size());
    require(segments > 0 && seats > 0, "座位或区段数量无效");
    result.used.resize(segments);
    std::vector<std::vector<int>> owner(seats, std::vector<int>(segments));
    std::vector<bool> conflictingSeat(seats, false);
    require(existingTickets >= 0, "既有票数无效");
    std::vector<bool> issued(existingTickets + trips.size() + 1, false);
    for (size_t i = 0; i < replies.size(); ++i) {
        require(trips[i].from >= 0 && trips[i].from < trips[i].to &&
                trips[i].to <= segments, "请求的区段无效");
        int id = replies[i].ticketNumber;
        int seat = replies[i].seatNumber - 1;
        require(id >= 0 && id < static_cast<int>(issued.size()), "票号无效或请求未完成");
        if (id == 0) {
            require(seat == -1, "无票时座位号应为 0");
            continue;
        }
        require(seat >= 0 && seat < seats && id > existingTickets && !issued[id],
                "座位已预售、座位号无效或票号重复");
        issued[id] = true;
        ++result.sold;
        bool conflict = false;
        for (int k = trips[i].from; k < trips[i].to; ++k) {
            if (initial) require(initial->at(seat).occupied.at(k) == 0, "已有车票区段不能再售");
            int& entry = owner[seat][k];
            if (entry != 0) {
                conflict = true;
                conflictingSeat[seat] = true;
                result.conflictWith[i] = entry;
                result.conflictWith[entry - 1] = static_cast<int>(i) + 1;
            } else {
                entry = static_cast<int>(i) + 1;
                ++result.used[k];
            }
        }
        if (conflict) ++result.oversold;  // 一张票即使两段都冲突也只计一次。
    }
    // 一个座位可以先后由两人以上使用，按座位计一次，列出一个共用人供详情查询。
    for (int i = 0; i < seats; ++i) {
        if (conflictingSeat[i]) continue;
        int first = 0;
        for (int user : owner[i]) {
            if (!user || user == first) continue;
            if (!first) first = user;
            else {
                if (!result.sharedWith[first - 1]) {
                    ++result.reused;
                    result.sharedWith[first - 1] = user;
                }
                result.sharedWith[user - 1] = first;
            }
        }
    }
    return result;
}

const vector<Stop> route1 = {{"合肥南", 530, 540}, {"巢湖东", 560, 565}, {"芜湖", 585, 585}};
const vector<Stop> route2 = {{"合肥南", 550, 560}, {"巢湖东", 580, 584}, {"芜湖", 605, 605}};

// 二、验票示例与命令行测试

void checkBoarding(Train& train, int ticket, const Passenger& who,
                   const std::string& station, int time, bool expected) {
    bool allowed = train.board(ticket, who, station, time);
    std::cout << "票号 " << ticket << "  " << who.name << "  " << station << "  "
              << std::setfill('0') << std::setw(2) << time / 60 << ':'
              << std::setw(2) << time % 60 << "  " << (allowed ? "通过" : "拒绝") << '\n';
    require(allowed == expected, "验票结果与预期不符");
}

void demo() {
    Train first("G01", route1, 1);
    Train second("G02", route2, 2);
    Passenger a{101, "甲", "示例身份01", "示例电话01", {}, {}};
    Passenger b{102, "乙", "示例身份02", "示例电话02", {}, {}};
    Passenger c{103, "丙", "示例身份03", "示例电话03", {}, {}};
    first.showRoute();
    second.showRoute();
    Booking firstPart = first.sell(a, 0, 1);
    Booking lastPart = first.sell(b, 1, 2);
    require(firstPart.seatNumber == 1 && lastPart.seatNumber == 1, "分段售票失败");
    require(first.sell(c, 0, 2).ticketNumber == 0, "全程票与已售区段冲突");
    std::cout << "G01  甲、乙分段使用 1 号座，丙申请全程票：无票\n";
    std::cout << "G01  验票结果\n";
    checkBoarding(first, firstPart.ticketNumber, b, "合肥南", 536, false);
    checkBoarding(first, lastPart.ticketNumber, b, "合肥南", 536, false);
    checkBoarding(first, firstPart.ticketNumber, a, "合肥南", 540, false);
    checkBoarding(first, firstPart.ticketNumber, a, "合肥南", 536, true);
    checkBoarding(first, firstPart.ticketNumber, a, "合肥南", 537, false);
    first.showAt(550);
    second.showAt(550);
    Booking wholeTrip = second.sell(c, 0, 2);
    require(wholeTrip.seatNumber == 1, "G02 全程票分配失败");
    require(second.board(wholeTrip.ticketNumber, c, "合肥南", 554), "丙验票失败");
    require(first.board(lastPart.ticketNumber, b, "巢湖东", 562), "乙验票失败");
    first.showAt(562);
    second.showAt(562);
}

void benchmark() {
    const int seats = testSeats;
    const int requests = testPassengers;
    const int repeats = 5;
    std::vector<Trip> trips(requests, {0, 2});
    // 逐轮数据可用 > rounds.csv 保存，终端仍显示各组汇总。
    std::cout << "threads,round,requests,sold,sold_out,oversold,seconds,requests_per_second\n";
    std::cerr << "Full route: " << seats << " seats, " << requests << " requests per round\n";
    std::cerr << "threads   rounds    sold    oversold    mean requests/s\n";
    for (int threads : {1, 2, 4, 8}) {
        double totalRate = 0;
        int totalSold = 0, totalConflicts = 0;
        for (int round = 1; round <= repeats; ++round) {
            Train train("G01", route1, seats);
            std::vector<Booking> replies(requests, {-1, 0});
            double seconds = runRequests(train, threads, trips, replies);
            Counts count = checkSales(seats, trips, replies, 0, int(route1.size())-1);
            std::cout << threads << ',' << round << ',' << requests << ','
                      << count.sold << ',' << requests - count.sold << ',' << count.oversold
                      << ',' << std::setprecision(12) << seconds << ',' << requests / seconds << '\n';
            require(count.sold == seats && count.oversold == 0, "全程售票核验失败");
            totalRate += requests / seconds;
            totalSold += count.sold;
            totalConflicts += count.oversold;
        }
        std::cerr << std::setw(7) << threads << std::setw(9) << repeats
                  << std::setw(8) << totalSold << std::setw(12) << totalConflicts
                  << std::setw(19) << std::fixed << std::setprecision(1)
                  << totalRate / repeats << '\n';
    }
}

void segmentTest() {
    const int seats = testSeats;
    const int requests = testPassengers;
    Train train("G01", route1, seats);
    std::vector<Trip> choices = {{0, 1}, {1, 2}, {0, 2}};
    std::mt19937 generator(48);
    std::uniform_int_distribution<int> pick(0, 2);
    std::vector<Trip> trips(requests);
    for (Trip& trip : trips) trip = choices[pick(generator)];
    std::vector<Booking> replies(requests, {-1, 0});
    runRequests(train, 8, trips, replies);
    Counts count = checkSales(seats, trips, replies, 0, int(route1.size())-1);
    std::cout << "Mixed routes: 8 threads, " << requests << " requests, seed 48\n"
              << "sold=" << count.sold << "  reused=" << count.reused
              << "  oversold=" << count.oversold << '\n'
              << "occupied: A-B=" << count.used[0] << "  B-C=" << count.used[1] << '\n';
    require(count.oversold == 0 && count.reused > 0, "分段售票核验失败");
}

// 三、终端输入与显示设置

// 两个平台都把按键转换成菜单使用的同一组键值。
enum Key { Up = 256, Down, Left, Right, EscapeKey, PgUp, PgDown, Quit, Ignore };

#ifdef _WIN32
// Windows 控制台：使用 UTF-8 输出中文，启用颜色与清屏。
struct Terminal {
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD outputMode = 0, inputMode = 0;
    UINT codePage = GetConsoleOutputCP();
    bool hasOutput = GetConsoleMode(output, &outputMode) != 0;
    bool hasInput = GetConsoleMode(input, &inputMode) != 0;
    bool active = false;

    explicit Terminal(bool interactive) {
        if (codePage) SetConsoleOutputCP(CP_UTF8);
        if (!interactive) return;
        if (hasInput)
            SetConsoleMode(input, inputMode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT));
        if (hasOutput)
            active = SetConsoleMode(output, outputMode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        if (active) cout << "\033[?1049h" << flush;
    }

    ~Terminal() {
        if (active) cout << "\033[0m\033[?25h\033[?1049l";
        cout.flush();
        if (hasInput) SetConsoleMode(input, inputMode);
        if (hasOutput) SetConsoleMode(output, outputMode);
        if (codePage) SetConsoleOutputCP(codePage);
    }
};

int readKey() {
    DWORD mode;
    bool console = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
    int key = console ? _getwch() : cin.get();
    if (key == EOF || key == 0xffff || key == 3 || key == 4 || key == 26) return Quit;
    if (key == '\r') return '\n';
    if (key == 27) return EscapeKey;
    if (console && (key == 0 || key == 224)) {
        switch (_getwch()) {
            case 72: return Up;
            case 80: return Down;
            case 75: return Left;
            case 77: return Right;
            case 73: return PgUp;
            case 81: return PgDown;
            default: return Ignore;
        }
    }
    return key < 128 ? key : Ignore;
}

int terminalRows() {
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) return 24;
    return info.srWindow.Bottom - info.srWindow.Top + 1;
}

#else
volatile sig_atomic_t interrupted = 0;

// 关闭行缓冲和按键回显，方向键无需回车。退出时恢复原来的终端设置。
struct Terminal {
    termios saved{};
    bool active = false;

    explicit Terminal(bool interactive) {
        if (!interactive || !isatty(STDOUT_FILENO) || tcgetattr(STDIN_FILENO, &saved) != 0) return;
        termios settings = saved;
        settings.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
        settings.c_iflag &= ~IXON;
        settings.c_cc[VMIN] = 1;
        settings.c_cc[VTIME] = 0;
        struct sigaction stop{};
        stop.sa_handler = [](int) { interrupted = 1; };
        for (int sig : {SIGINT, SIGTERM, SIGHUP}) sigaction(sig, &stop, nullptr);
        active = tcsetattr(STDIN_FILENO, TCSANOW, &settings) == 0;
        if (active) cout << "\033[?1049h";
    }

    ~Terminal() {
        if (active) {
            tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
            cout << "\033[0m\033[?25h\033[?1049l" << flush;
        }
    }
};

int nextByte(int timeout) {
    pollfd input{STDIN_FILENO, POLLIN, 0};
    if (interrupted) return Quit;
    int state = poll(&input, 1, timeout);
    if (state == 0) return EscapeKey;
    unsigned char c;
    if (state < 0 || read(STDIN_FILENO, &c, 1) != 1 || c == 3 || c == 4) return Quit;
    return c;
}

int readKey() {
    static int pending = -1;
    int key = pending < 0 ? nextByte(-1) : std::exchange(pending, -1);
    if (key == '\r') return '\n';
    if (key != 27) return key;
    int prefix = nextByte(60);
    if (prefix == EscapeKey) return EscapeKey;
    if (prefix != '[' && prefix != 'O') {
        pending = prefix;
        return EscapeKey;
    }
    string digits;
    for (int i = 0; i < 16; ++i) {
        int c = nextByte(60);
        if (c == Quit || c == EscapeKey) return c;
        if (c == 'A') return Up;
        if (c == 'B') return Down;
        if (c == 'C') return Right;
        if (c == 'D') return Left;
        if (c == '~' && digits == "5") return PgUp;
        if (c == '~' && digits == "6") return PgDown;
        if (c >= 64 && c <= 126) return Ignore;
        digits += char(c);
    }
    return Ignore;
}

int terminalRows() {
    winsize size{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_row) return size.ws_row;
    return 24;
}

#endif

// 四、乘客购票、并发对照与菜单操作

string clockText(int minutes) {
    ostringstream text;
    text << setfill('0') << setw(2) << minutes / 60 << ':' << setw(2) << minutes % 60;
    return text.str();
}

// 课堂模拟时刻表，时间为从当天 00:00 起的分钟数。
struct Service {
    string name;
    int seats;
    vector<Stop> stops;
};

const vector<Service> services = {
    {"G01", 1, route1},
    {"G02", 2, route2},
    {"G03", 576, {
        {"合肥南",480,490}, {"巢湖东",510,513}, {"芜湖",533,537},
        {"宣城",555,558}, {"郎溪南",576,578}, {"广德南",590,593},
        {"安吉",608,610}, {"湖州",628,631}, {"杭州西",658,658}
    }},
    {"G04", 1152, {
        {"合肥南",500,510}, {"巢湖东",530,533}, {"无为",547,549},
        {"铜陵北",564,567}, {"南陵",580,582}, {"泾县",595,598},
        {"旌德",611,613}, {"黄山北",635,640}, {"婺源",662,665},
        {"上饶",688,692}, {"南平市",739,743}, {"福州",796,796}
    }}
};

string tripText(const Service& service, const Trip& trip) {
    return service.stops.at(trip.from).name + " -> " + service.stops.at(trip.to).name;
}

struct Counter {
    vector<unique_ptr<Train>> trains;
    vector<string> history;
    vector<unique_ptr<Passenger>> passengers;
    int train = 1;
    int nextId = 1;
    Trip trip{0, 1};

    Counter() {
        for (const Service& service : services) {
            trains.push_back(make_unique<Train>(service.name,service.stops,service.seats));
        }
    }

    Train& selectedTrain() { return *trains.at(train-1); }
    const Service& selectedService() const { return services.at(train-1); }

    bool hasTickets() const {
        for (auto& t : trains) if (!t->records().empty()) return true;
        return false;
    }

    void refreshHistory() {
        vector<pair<int,string>> ordered;
        for (size_t i=0; i<trains.size(); ++i) {
            for (const Ticket& t : trains[i]->records()) {
                if (t.passengerName.find("乘客") != 0) continue;
                ordered.emplace_back(t.passengerId, t.passengerName + "   " + t.train + "   "
                    + tripText(services[i],{t.from,t.to}) + "   " + clockText(t.departure) + " - "
                    + clockText(t.arrival) + "   " + to_string(t.seat+1) + " 号座   票号 " + to_string(t.number));
            }
        }
        sort(ordered.begin(),ordered.end());
        history.clear();
        for (auto& item : ordered) history.push_back(item.second);
    }

    string journey() const {
        const auto& service = selectedService();
        return service.name + "   " + tripText(service,trip) + "   "
             + clockText(service.stops[trip.from].departure)
             + " - " + clockText(service.stops[trip.to].arrival);
    }

    string purchase() {
        auto person = make_unique<Passenger>();
        Passenger& passenger = *person;
        passenger.id = nextId;
        passenger.identity = "ID-" + to_string(passenger.id);
        passenger.phone = "TEL-" + to_string(passenger.id);
        passenger.name = "乘客" + to_string(passenger.id);
        // 票面座位由 sell 在锁内自动分配。
        Booking ticket = selectedTrain().sell(passenger, trip.from, trip.to);
        if (!ticket.ticketNumber) return journey() + "   无票";
        ++nextId;
        passengers.push_back(std::move(person));
        history.push_back(passenger.name + "   " + journey() + "   " +
                          to_string(ticket.seatNumber) + " 号座   票号 " + to_string(ticket.ticketNumber));
        return "购票成功   " + to_string(ticket.seatNumber) + " 号座";
    }
};

// 交互数据保存在本机。只存车票和验票时刻，座位状态从车票重建。
struct RecordStore {
    std::filesystem::path file;
#ifndef _WIN32
    int handle = -1;
#endif

    RecordStore() {
        namespace fs = std::filesystem;
        fs::path dir;
        if (const char* path = getenv("RAILTEST_DATA_DIR")) dir = path;
#ifdef _WIN32
        else if (const char* home = getenv("LOCALAPPDATA")) dir = fs::path(home) / "railtest";
#else
        else if (const char* home = getenv("HOME")) dir = fs::path(home) / "Library/Application Support/railtest";
#endif
        if (dir.empty()) throw runtime_error("找不到本地记录目录");
        fs::create_directories(dir);
        file = dir / "tickets-v1.txt";
#ifndef _WIN32
        // 避免两个独立终端同时覆盖同一份存档。
        handle = open((dir/"session.lock").c_str(), O_CREAT|O_RDWR, 0600);
        if (handle < 0) throw runtime_error("无法打开存档目录");
        if (flock(handle, LOCK_EX|LOCK_NB) != 0) {
            close(handle);
            throw runtime_error("另一个终端正在使用此存档，请先退出那个 railtest");
        }
#endif
    }

    ~RecordStore() {
#ifndef _WIN32
        if (handle >= 0) close(handle);
#endif
    }

    void save(const Counter& c, int time, int seat) const {
        auto tmp = file;
        tmp += ".new";
        ofstream out(tmp,ios::trunc);
        out << "railtest-v1 " << c.train << ' ' << c.nextId << ' ' << time << ' ' << seat << '\n';
        for (auto& train : c.trains) {
            const auto tickets = train->records();
            out << tickets.size() << '\n';
            for (auto& t : tickets) {
                out << t.passengerId << ' ' << t.passengerName << ' ' << t.seat << ' '
                    << t.from << ' ' << t.to << ' ' << t.boardedAt << '\n';
            }
        }
        out << "END\n";
        out.close();
        if (!out) throw runtime_error("保存记录失败，原存档未修改");
        std::filesystem::rename(tmp,file);
    }

    void load(Counter& c, int& time, int& seat) const {
        if (!std::filesystem::exists(file)) return;
        ifstream in(file);
        string version;
        require((in >> version >> c.train >> c.nextId >> time >> seat) &&
                version == "railtest-v1" && c.train >= 1 && c.train <= int(c.trains.size())
                && c.nextId >= 1 && c.nextId <= 999999999 && time >= 0 && time < 1440
                && seat >= 1 && seat <= c.selectedTrain().capacity(), "存档头无效，已保留原文件");
        set<int> seen;
        for (auto& train : c.trains) {
            int count;
            require((in >> count) && count >= 0 && count < c.nextId, "存档票数无效");
            for (int i=0; i<count; ++i) {
                int person, idx, from, to, boarded;
                string name;
                require((in >> person >> name >> idx >> from >> to >> boarded) &&
                        person < c.nextId && seen.insert(person).second &&
                        (name=="乘客"+to_string(person) || name=="用户"+to_string(person) ||
                         name=="预售"+to_string(person)), "存档车票无效");
                train->recordIssued(person,name,idx,from,to,boarded);
            }
        }
        string end;
        require((in >> end) && end=="END" && !(in >> end), "存档不完整，已保留原文件");
    }
};
// 单个区段的读写是原子操作，但从查找空座到写入票号之间没有互斥保护。
struct TestSeat {
    vector<atomic<int>> occupied;
    explicit TestSeat(const Seat& source) : occupied(source.occupied.size()) {
        for (size_t k = 0; k < occupied.size(); ++k)
            occupied[k].store(source.occupied[k]);
    }
};

double runWithoutLock(const vector<Seat>& initial, int threads, int presold,
                      const vector<Trip>& trips, vector<Booking>& replies) {
    vector<TestSeat> seats;
    seats.reserve(initial.size());
    for (const auto& source : initial) seats.emplace_back(source);
    // 先保留每份结果，线程结束后再把全部车票写进车次，包括冲突票。
    atomic<int> nextTicket{presold + 1};
    return runWorkers(threads, static_cast<int>(trips.size()), [&](int i) {
        const Trip& trip = trips[i];
        int seat = findSeat(seats, trip.from, trip.to);
        if (seat < 0) {
            replies[i] = {0, 0};
            return;
        }
        int id = nextTicket.fetch_add(1);
        for (int k = trip.from; k < trip.to; ++k) {
            seats[seat].occupied[k].store(id);
        }
        replies[i] = {id, seat + 1};
    });
}

struct Race {
    int mode;
    bool useLock;
    const Service& service;
    int people, threads, seats;
    vector<Trip> trips;
    vector<Booking> replies;
    Counts counts;
    double milliseconds = 0;
    int winner = 0;
    int presold = 0;
    int firstUser = 1;
    int firstSeat = 0;
    int affected = 0;

    Race(int scenario, int n, int workers, bool protect, const Service& line, Train& train, int& nextId)
        : mode(scenario), useLock(protect), service(line), people(n), threads(workers),
          seats(line.seats), trips(n, {0, int(line.stops.size())-1}), replies(n, {-1, 0}) {
        const int terminal = int(line.stops.size()) - 1;
        if (mode == 2) {
            // 按长度从短到长列出所有合法起止站，三站时沿用原来的顺序。
            vector<Trip> choices;
            for (int length = 1; length <= terminal; ++length)
                for (int from = 0; from + length <= terminal; ++from)
                    choices.push_back({from,from+length});
            mt19937 generator(48);
            uniform_int_distribution<int> pick(0, int(choices.size())-1);
            for (Trip& trip : trips) trip = choices[pick(generator)];
        }
        if (nextId > 999999999 - people - seats) throw runtime_error("模拟乘客编号已满");
        auto open = train.availableSeats(0,terminal);
        if (mode == 1) {
            // 原有分段车票不动。仅把可售全程座位补售至剩一张。
            for (size_t i=0; i+1<open.size(); ++i) {
                Passenger p;
                p.id = nextId++;
                p.name = "预售" + to_string(p.id);
                require(train.sell(p,0,terminal,open[i]).seatNumber == open[i], "预售失败");
                ++presold;
            }
        }
        firstUser = nextId;
        auto initial = train.copySeats();
        int existing = int(train.records().size());
        if (useLock) {
            milliseconds = runRequests(train, threads, trips, replies, firstUser) * 1000;
        } else {
            milliseconds = runWithoutLock(initial, threads, existing, trips, replies) * 1000;
        }
        counts = checkSales(seats, trips, replies, existing, terminal, &initial);
        if (!useLock) {
            // 按原始票号存入车次，不能再次分配座位或只保留最后写入的用户。
            vector<int> order(counts.sold, -1);
            for (int i=0;i<people;++i)
                if (replies[i].ticketNumber) order.at(replies[i].ticketNumber-existing-1) = i;
            for (int i : order) {
                int person = firstUser+i;
                train.recordIssued(person,"用户"+to_string(person),replies.at(i).seatNumber-1,
                                   trips[i].from,trips[i].to);
            }
        }
        if (counts.sold) nextId += people;
        for (int i=0;i<people;++i) {
            if (counts.conflictWith[i]) ++affected;
            if (replies[i].ticketNumber && !firstSeat) firstSeat = replies[i].seatNumber;
            if (mode == 1 && counts.sold == 1 && replies[i].ticketNumber) winner = firstUser+i;
        }
    }

    void printRow(int i) const {
        const Booking& ticket = replies[i];
        const string journey = tripText(service,trips[i]);
        // 中文站名每字占两个终端列；中间的箭头和空格占四列。
        int width = int(journey.size()-4)/3*2 + 4;
        cout << "用户" << left << setw(7) << firstUser + i << journey << string(max(0,16-width),' ');
        if (ticket.ticketNumber == 0) {
            cout << "    无票    -       -       -\n";
            return;
        }
        cout << (counts.conflictWith[i] ? "    冲突    " : "    成功    ")
             << setw(8) << ticket.ticketNumber << setw(8) << ticket.seatNumber;
        if (counts.conflictWith[i])
            cout << "与用户" << firstUser + counts.conflictWith[i] - 1 << " 重叠";
        else if (counts.sharedWith[i])
            cout << "与用户" << firstUser + counts.sharedWith[i] - 1 << " 分段共用";
        else
            cout << "无重复";
        cout << '\n';
    }

    vector<int> selectRows(int kind, int number) const {
        vector<int> rows;
        for (int i = 0; i < people; ++i) {
            if (kind == 3 && firstUser + i != number) continue;
            if (kind == 4 && replies[i].seatNumber != number) continue;
            if (kind == 5 && !replies[i].ticketNumber) continue;
            if (kind == 6 && !counts.sharedWith[i]) continue;
            if (kind == 7 && !counts.conflictWith[i]) continue;
            rows.push_back(i);
        }
        if (kind == 4) {
            stable_sort(rows.begin(), rows.end(), [&](int a, int b) {
                return trips[a].from < trips[b].from;
            });
        }
        return rows;
    }
};

enum Page { Home, Ledger, Boarding, State, Lookup, Buy, Origin, Destination, Confirm, Reset, Test, People, Threads, Results, UserQuery, SeatQuery };
using Option = pair<int, string>;

// 主页、功能索引和抢票菜单使用同一组名称和操作。
struct Command {
    string group, name, label;
};

const vector<Command> homeItems = {
    {"乘车服务","buy","乘客购票"}, {"乘车服务","board","乘客验票"},
    {"信息查询","state","列车状态查询"}, {"信息查询","lookup","座位乘客查询"},
    {"并发实验","test","并发抢票测试"}
};
const vector<Command> testItems = {
    {"抢票场景","full","全程抢票"}, {"抢票场景","mix","随机区间"},
    {"抢票场景","last","抢最后一张票"}, {"实验设置","set","人数与线程数"}
};
const vector<Command> toolsMenu = {
    {"信息查询","tickets","累计出票明细"},
    {"演示数据","sample","载入四车示例"}, {"演示数据","reset","重置车次记录"}
};
const vector<Command> resultItems = {
    {"本轮订单","all","全部订单"}, {"本轮订单","won","已出票"},
    {"本轮订单","conflict","冲突用户"}, {"本轮订单","shared","分段共用"},
    {"本轮订单","user","按用户查找"}, {"本轮订单","seat","按座位查找"}
};

int numberOf(const string& text) {
    if (text.empty() || text.size() > 9 || text.find_first_not_of("0123456789") != string::npos)
        return -1;
    return stoi(text);
}

struct App {
    Page page = Home;
    unique_ptr<Counter> counter = make_unique<Counter>();
    unique_ptr<Race> race;
    RecordStore store;
    int lookupSeat = 1;
    int listPage = 0;
    vector<string> details;
    int people = testPassengers, threads = 8, pendingPeople = testPassengers;
    vector<int> rows;
    int cursor = 0;
    int pageSize = 8;
    string input, message;
    bool quit = false;
    bool useLock = true;
    bool search = false;
    int commandIndex = 0;
    string query, indexNotice;
    int homeCursor = 0, testCursor = 0;
    int filterKind = 8, filterValue = 0;
    int detailSeat = 0, listCursor = 0;
    int queryCursor = 0;

    int resetTrain = 0;
    int ledgerTrain = 0;
    vector<Ticket> ledger;
    // 手动购票、验票与抢票都使用同一份列车记录。
    vector<string> fields;
    bool replacing = true;
    int minute = 550;

    App() {
        store.load(*counter,minute,lookupSeat);
        counter->refreshHistory();
    }

    void save() { store.save(*counter,minute,lookupSeat); }

    void openLedger(int trainNumber) {
        ledgerTrain = trainNumber ? trainNumber : counter->train;
        ledger = counter->trains.at(ledgerTrain-1)->records();
        stable_sort(ledger.begin(), ledger.end(), [](const Ticket& a,const Ticket& b) {
            if (a.conflict != b.conflict) return a.conflict;
            if (a.seat != b.seat) return a.seat < b.seat;
            return a.from < b.from;
        });
        go(Ledger);
    }

    void ledgerKey(int key) {
        if (ledger.empty()) return;
        int last = int(ledger.size()) - 1;
        if (key == Left && cursor >= pageSize) cursor = (cursor/pageSize-1)*pageSize;
        if (key == Right && cursor/pageSize < last/pageSize) cursor = (cursor/pageSize+1)*pageSize;
        if (key == Up && cursor % pageSize) --cursor;
        if (key == Down && (cursor+1)%pageSize && cursor < last) ++cursor;
        if (key == '\n') {
            int seat = ledger[cursor].seat+1;
            counter->train = ledgerTrain;
            lookupSeat = seat;
            int row = cursor;
            openForm(Lookup);
            ledgerReturn = row;
        }
    }

    int ledgerReturn = -1;

    void go(Page next, string notice = "") {
        listPage = 0;
        details.clear();
        ledgerReturn = -1;
        page = next;
        message = notice;
        input.clear();
        cursor = next == Home ? homeCursor : next == Test ? testCursor : 0;
        search = false;
    }

    void back() {
        switch (page) {
            case Home: return;
            case Lookup:
                if (ledgerReturn >= 0) {
                    int row = ledgerReturn;
                    go(Ledger);
                    cursor = row;
                } else go(Home);
                break;
            case Origin: go(Buy); cursor = counter->train - 1; break;
            case Destination: go(Origin); cursor = counter->trip.from; break;
            case Confirm: go(Destination); cursor = counter->trip.to - counter->trip.from - 1; break;
            case Threads: go(People); break;
            case People: go(Test); break;
            case Results:
                if (detailSeat) {
                    filter(filterKind,filterValue);
                    cursor = listCursor;
                } else if (filterKind != 8) filter(8);
                else go(Test);
                break;
            case UserQuery: case SeatQuery: go(Results); cursor = queryCursor; break;
            default: go(Home);
        }
    }

    vector<Option> choices() const {
        switch (page) {
            case Buy: {
                vector<Option> options;
                for (const auto& line : services) {
                    const auto& stops = line.stops;
                    string dest = stops.back().name;
                    if (dest.size() == 6) dest += "  ";
                    string label = line.name + "   " + stops.front().name + " → " + dest
                        + "   " + clockText(stops.front().departure) + " - " + clockText(stops.back().arrival)
                        + "   " + (stops.size()<10 ? " " : "") + to_string(stops.size()) + " 站"
                        + "   " + to_string(line.seats) + " 座";
                    auto& train = *counter->trains[options.size()];
                    int left = int(train.availableSeats(0,int(stops.size())-1).size());
                    label += "   余 " + to_string(left);
                    options.emplace_back(int(options.size())+1,label);
                }
                return options;
            }
            case Origin: case Destination: {
                vector<Option> options;
                const auto& stops = counter->selectedService().stops;
                bool origin = page == Origin;
                int begin = origin ? 0 : counter->trip.from+1;
                int end = int(stops.size()) - (origin ? 1 : 0);
                for (int i = begin; i < end; ++i) {
                    const auto& stop = stops[i];
                    int time = origin ? stop.departure : stop.arrival;
                    options.emplace_back(i+1,clockText(time) + "   " + stop.name);
                }
                return options;
            }
            case Confirm: return {{1,"确认购票（自动分配座位）"}};
            case Reset: return {{1, string("确认清空") +
                (resetTrain ? services.at(resetTrain-1).name : "全部四趟车") + "的购票、抢票和验票记录"}};
            default: return {};
        }
    }

    void run(int mode, int trainNumber) {
        counter->train = trainNumber ? trainNumber : 3;
        race = make_unique<Race>(mode, people, threads, useLock, counter->selectedService(),
                                 counter->selectedTrain(),counter->nextId);
        lookupSeat = race->firstSeat ? race->firstSeat : 1;
        for (const auto& t : counter->selectedTrain().records())
            if (t.conflict) { lookupSeat = t.seat+1; break; }
        save();
        filter(8);
    }

    void toggleLock() {
        useLock = !useLock;
        if (page == Results) run(race->mode,counter->train);
        else go(Test);
    }

    void filter(int kind, int value = 0) {
        filterKind = kind;
        filterValue = value;
        detailSeat = 0;
        rows = race->selectRows(kind, value);
        go(Results);
    }

    bool inForm() const { return page == Boarding || page == State || page == Lookup; }

    int formNumber() const {
        int n = numberOf(fields[0]);
        return n >= 1 && n <= int(services.size()) ? n : 0;
    }

    Train& formTrain() { return *counter->trains.at(formNumber()-1); }
    const Service& formService() const { return services.at(formNumber()-1); }

    void openForm(Page next) {
        go(next);
        replacing = true;
        string train = to_string(counter->train);
        if (page == State) fields = {clockText(minute)};
        if (page == Lookup) fields = {train, to_string(lookupSeat), clockText(minute)};
        if (page != Boarding) { submitForm(); return; }
        fields = {train, "1", "1", "1", clockText(minute)};
        for (const Ticket& t : formTrain().records()) {
            if (t.boardedAt >= 0 || t.conflict) continue;
            fields = {train, to_string(t.number), to_string(t.passengerId),
                      to_string(t.from + 1), clockText(max(formService().stops[t.from].arrival, t.departure - (t.from == 0 ? 4 : 3)))};
            break;
        }
    }

    // 仅在空白会话下加载，使用与手动操作相同的售票与验票流程。
    void sample() {
        if (counter->hasTickets()) {
            go(Buy, "已有车票，请先用 /reset 清空记录。");
            return;
        }
        auto& c = *counter;
        auto ride = [&](int n, Trip trip, int time) {
            c.train = n;
            c.trip = trip;
            c.purchase();
            const Passenger& person = *c.passengers.back();
            const string& station = c.selectedService().stops[trip.from].name;
            require(c.selectedTrain().board(person.tickets.back().second, person, station, time), "示例验票失败");
        };
        ride(1, {0,1}, 536);
        ride(1, {1,2}, 562);
        ride(2, {0,2}, 554);
        ride(3, {0,3}, 488);
        ride(3, {3,6}, 556);
        ride(3, {6,8}, 609);
        ride(4, {0,11}, 507);
        ride(4, {1,7}, 531);
        c.train = 1;
        minute = 550;
        lookupSeat = 1;
        save();
        openForm(State);
    }

    static int parseTime(string s) {
        if (s.size() == 5 && s[2] == ':') s.erase(2,1);
        if (s.size() != 4 || numberOf(s) < 0) return -1;
        int h = numberOf(s.substr(0,2)), m = numberOf(s.substr(2));
        return h < 24 && m < 60 ? h * 60 + m : -1;
    }

    void formKey(int key) {
        if (key==Left || key==Right) {
            int last = details.empty() ? 0 : (int(details.size())-1)/detailSize();
            listPage = clamp(listPage+(key==Right ? 1 : -1),0,last);
            return;
        }
        if (key == Up || key == Down) {
            cursor = clamp(cursor + (key == Up ? -1 : 1), 0, int(fields.size()) - 1);
            replacing = true;
            return;
        }
        if (key == '\n') { submitForm(); replacing = true; return; }
        string& s = fields[cursor];
        bool clock = cursor + 1 == static_cast<int>(fields.size());
        if (key != 127 && key != 8 && !(key >= '0' && key <= '9') && !(clock && key == ':')) return;
        message.clear();
        details.clear();
        if (key == 127 || key == 8) {
            if (!s.empty()) s.pop_back();
            replacing = false;
        } else {
            if (replacing) s.clear();
            if (s.size() < 9) s += char(key);
            replacing = false;
        }
    }

    string trainState(Train& train, const string& name, int time) {
        auto sold = train.records();
        set<int> used;
        int aboard = 0, conflicts = 0, holding = 0;
        string riders;
        for (const Ticket& t : sold) {
            used.insert(t.seat);
            if (t.departure <= time && time < t.arrival) ++holding;
            if (t.conflict) ++conflicts;
            if (Train::isOnboard(t,time)) {
                if (aboard < 2) riders += "   " + t.passengerName + "/" + to_string(t.seat+1) + "号座";
                ++aboard;
            }
        }
        if (aboard > 2) riders += " 等";
        string out = name + "   " + train.positionAt(time) + riders + "   在车 "
                   + to_string(aboard) + "/" + to_string(train.capacity()) + "   行程中持票 " + to_string(holding) + " 人";
        out += "\n      已售 " + to_string(sold.size()) + " 张   已售座位 " +
               to_string(used.size()) + "/" + to_string(train.capacity()) +
               "   全程余票 " + to_string(train.capacity()-int(used.size()));
        out += conflicts ? "   \033[1;31m冲突 " + to_string(conflicts) + " 人\033[0m" : "   冲突 0 人";
        return out;
    }

    string seatState(Train& train, int seat, int time) {
        if (seat < 1 || seat > train.capacity()) return "座位号无效，范围 1 至 " + to_string(train.capacity());
        string occupant = "当前无人";
        for (const Ticket& t : train.records(seat)) {
            bool aboard = Train::isOnboard(t,time);
            if (aboard) occupant = "在座 " + t.passengerName;
            string state = t.conflict ? "冲突" : aboard ? "在车" : time >= t.arrival ? "行程已结束" :
                time >= t.departure ? "未乘车" : "尚未上车";
            string row = "票号 " + to_string(t.number) + "   " + t.passengerName + "   "
                + tripText(formService(),{t.from,t.to}) + "   " + clockText(t.departure) + "-"
                + clockText(t.arrival) + "   " + state;
            details.push_back(t.conflict ? "\033[1;31m"+row+"\033[0m" : row);
        }
        return to_string(seat) + " 号座   " + occupant +
            (details.empty() ? "\n尚未售票" : "   已售 " + to_string(details.size()) + " 张");
    }

    int detailSize() const { return max(1,terminalRows()-16); }

    void drawDetails() const {
        if (details.empty()) return;
        int size = detailSize();
        int first = min(listPage*size, ((int(details.size())-1)/size)*size);
        for (int i=first;i<min(first+size,int(details.size()));++i) cout << details[i] << '\n';
        if (int(details.size())>size)
            cout << "←→ 翻页   " << first/size+1 << "/" << (details.size()+size-1)/size << '\n';
    }

    void submitForm() {
        listPage = 0;
        details.clear();
        int time = parseTime(fields.back());
        if (time < 0) { message = "时间应为 00:00 至 23:59"; return; }
        fields.back() = clockText(time);
        if (page == State) {
            minute = time;
            message.clear();
            for (size_t i = 0; i < services.size(); ++i)
                message += (i ? "\n" : "") + trainState(*counter->trains[i], services[i].name, time);
            return;
        }
        if (!formNumber()) { message="车次编号应为 1 至 4"; return; }
        auto& train = formTrain();
        string label = formService().name + "   " + clockText(time) + "   ";
        if (page == Lookup) {
            minute = time;
            message = label + seatState(train, numberOf(fields[1]), time);
            return;
        }
        int stop = numberOf(fields[3]);
        if (stop < 1 || stop > int(formService().stops.size())) { message = "车站编号无效"; return; }
        string error = train.checkIn(numberOf(fields[1]), numberOf(fields[2]),
                                     formService().stops[stop-1].name, time);
        message = error.empty() ? label + "验票通过   乘客" + fields[2] + " 已上车"
                                : "拒绝上车   " + error;
        if (error.empty()) {
            minute = time;
            counter->train = formNumber();
            lookupSeat = train.records().at(numberOf(fields[1])-1).seat+1;
            save();
        }
    }

    void drawForm() {
        vector<string> labels;
        if (page == Boarding) labels = {"车次","票号","乘客编号","上车站","时间"};
        if (page == Lookup) labels = {"车次","座位号","时间"};
        if (page == State) labels = {"时间"};
        if (page != State) {
            cout << "车次编号  1 G01    2 G02    3 G03    4 G04\n";
            if (formNumber()) {
                const auto& svc = formService();
                cout << svc.name << "   " << svc.stops.size() << " 站   共 " << svc.seats << " 座\n";
                if (page == Boarding) {
                    for (size_t i = 0; i < svc.stops.size(); ++i) {
                        cout << i+1 << " " << svc.stops[i].name;
                        cout << ((i+1)%5==0 || i+1==svc.stops.size() ? "\n" : "   ");
                    }
                }
            }
            cout << '\n';
        }
        for (int i = 0; i < int(fields.size()); ++i)
            cout << (i == cursor ? "\033[1;36m> " : "  ") << labels[i] << "   " << fields[i] << "\033[0m\n";
        if (!message.empty()) cout << "\n" << message << '\n';
        drawDetails();
        if (page == State) cout << "\n/tickets 加车次编号查看明细，如 /tickets 3\n";
        if (page == Boarding) {
            if (!counter->hasTickets()) cout << "\n请先购票  /buy\n";
            else if (formNumber()) {
                auto tickets = formTrain().records();
                int id = numberOf(fields[1]);
                int start = clamp(id-2,0,max(0,int(tickets.size())-3));
                for (int i=start; i<min(start+3,int(tickets.size())); ++i) {
                    const Ticket& t = tickets[i];
                    cout << (t.number == id ? "\n> " : "\n  ")
                         << "票号 " << t.number << "  " << t.passengerName
                         << "  " << tripText(formService(),{t.from,t.to}) << "  " << t.seat+1 << "号座"
                         << (t.conflict ? "  冲突" : t.boardedAt >= 0 ? "  已验" : "  未验");
                }
                cout << '\n';
                if (id>0 && id<=int(tickets.size())) {
                    const auto& stop = formService().stops[tickets[id-1].from];
                    cout << "验票时间  " << stop.name << "   " << clockText(stop.arrival)
                         << " 至 " << clockText(stop.departure) << " 前\n";
                } else if (tickets.empty()) cout << "该车次暂无车票\n";
            }
        }
        cout << "\n";
        if (fields.size()>1) cout << "↑↓ 选字段   ";
        cout << "数字输入（如 0922）   回车" << (page == Boarding ? "验票" : "查询");
    }


    void choose(int n) {
        switch (page) {
            case Buy:
                counter->train = n; lookupSeat = 1; go(Origin);
                break;
            case Origin:
                counter->trip.from = n - 1;
                go(Destination);
                break;
            case Destination:
                counter->trip.to = n - 1;
                if (counter->selectedTrain().availableSeats(counter->trip.from, n-1).empty())
                    go(Buy, counter->journey() + "   无票");
                else go(Confirm);
                break;
            case Confirm:
                go(Buy, counter->purchase());
                lookupSeat = counter->selectedTrain().records().back().seat+1;
                save();
                break;
            case Reset:
                if (resetTrain) {
                    const auto& svc = services.at(resetTrain-1);
                    counter->trains[resetTrain-1] = make_unique<Train>(svc.name,svc.stops,svc.seats);
                    counter->train = resetTrain;
                    counter->refreshHistory();
                } else {
                    counter = make_unique<Counter>();
                    useLock = true;
                }
                minute = 550;
                lookupSeat = 1;
                race.reset();
                rows.clear();
                ledger.clear();
                save();
                go(Home, "已清空" + (resetTrain ? counter->selectedService().name : "全部车次") + "记录");
                break;
            case People:
                pendingPeople = n;
                go(Threads);
                break;
            case Threads:
                people = pendingPeople;
                threads = n;
                go(Test);
                break;
            case UserQuery: filter(3, n); break;
            case SeatQuery: filter(4, n); break;
            default: break;
        }
    }

    void enterNumber(int n) {
        int low = page == People ? 2 : 1;
        int high = testPassengers;
        if (page == Threads) high = min(pendingPeople, 32);
        if (page == UserQuery) { low = race->firstUser; high = low + race->people - 1; }
        if (page == SeatQuery) high = race->seats;
        if (n >= low && n <= high) choose(n);
        else message = "范围 " + to_string(low) + " - " + to_string(high);
        input.clear();
    }

    // 索引只负责选中操作，回车才执行。打开和关闭索引不会改动原页面。
    vector<Command> matching() const {
        vector<Command> matches;
        string prefix = query.substr(0, query.find(' '));
        auto append = [&](const vector<Command>& items) {
            for (const auto& item : items)
                if (item.name.find(prefix) == 0) matches.push_back(item);
        };
        if (page == Results) append(resultItems);
        append(homeItems);
        append(testItems);
        append(toolsMenu);
        return matches;
    }

    void activate(const string& cmd, const string& arg = "") {
        for (int i = 0; i < int(homeItems.size()); ++i)
            if (homeItems[i].name == cmd) homeCursor = i;
        for (int i = 0; i < int(testItems.size()); ++i)
            if (testItems[i].name == cmd) { homeCursor = 4; testCursor = i; }

        if (cmd == "buy") go(Buy);
        else if (cmd == "board") openForm(Boarding);
        else if (cmd == "state") openForm(State);
        else if (cmd == "lookup") openForm(Lookup);
        else if (cmd == "test") go(Test);
        else if (cmd == "sample") { sample(); homeCursor = page == State ? 2 : 0; }
        else if (cmd == "tickets") openLedger(arg.empty() ? 0 : numberOf(arg));
        else if (cmd == "reset") { resetTrain = arg.empty() ? 0 : numberOf(arg); go(Reset); }
        else if (cmd == "set") go(People);
        else if (cmd == "last") run(1,arg.empty() ? 0 : numberOf(arg));
        else if (cmd == "mix") run(2,arg.empty() ? 0 : numberOf(arg));
        else if (cmd == "full") run(3,arg.empty() ? 0 : numberOf(arg));
        else if (cmd == "won") filter(5);
        else if (cmd == "shared") filter(6);
        else if (cmd == "conflict") filter(7);
        else if (cmd == "all") filter(8);
        else if (cmd == "user" || cmd == "seat") {
            queryCursor = cursor;
            go(cmd == "user" ? UserQuery : SeatQuery);
            if (!arg.empty()) enterNumber(numberOf(arg));
        }
    }

    void commandKey(int key) {
        auto matches = matching();
        indexNotice.clear();
        if (key == EscapeKey) { search = false; return; }
        if (key == Up || key == Down) {
            if (!matches.empty())
                commandIndex = clamp(commandIndex + (key == Up ? -1 : 1), 0, int(matches.size())-1);
        } else if (key == '\n' && !matches.empty()) {
            string cmd = matches[commandIndex].name;
            size_t space = query.find(' ');
            string arg = space == string::npos ? "" : query.substr(space + 1);
            if (!arg.empty() && (cmd == "full" || cmd == "last" || cmd == "mix" || cmd == "tickets" || cmd == "reset")) {
                if (arg.size()==3 && (arg[0]=='G' || arg[0]=='g')) arg.erase(0,1);
                if (numberOf(arg)<1 || numberOf(arg)>int(services.size())) {
                    indexNotice = "车次编号应为 1 至 4";
                    return;
                }
            } else if (!arg.empty() && cmd != "user" && cmd != "seat") {
                indexNotice = "该命令无需参数";
                return;
            }
            activate(cmd,arg);
        } else if (key == 127 || key == 8) {
            if (!query.empty()) query.pop_back();
            commandIndex = 0;
        } else if (key >= 32 && key < 127 && query.size() < 32) {
            query += char(key);
            commandIndex = 0;
        }
    }

    void resultKey(int key) {
        int last = max(0, int(rows.size()) - 1);
        message.clear();
        if (key == Left && cursor >= pageSize) cursor = (cursor / pageSize - 1) * pageSize;
        if (key == Right && cursor / pageSize < last / pageSize) cursor = (cursor / pageSize + 1) * pageSize;
        if (key == Up && cursor % pageSize != 0) --cursor;
        if (key == Down && (cursor+1) % pageSize != 0) cursor = min(last, cursor + 1);
        if (key != '\n' || rows.empty() || detailSeat || filterKind == 4) return;
        int seat = race->replies[rows[cursor]].seatNumber;
        if (seat == 0) { message = "该用户未购得车票"; return; }
        listCursor = cursor;
        detailSeat = seat;
        rows = race->selectRows(4,seat);
        cursor = 0;
    }

    void menuKey(int key) {
        auto options = choices();
        int size = int(options.size());
        if (page == Home) size = int(homeItems.size());
        if (page == Test) size = int(testItems.size());
        if (size == 0) return;
        if (key == Up || key == Down)
            cursor = clamp(cursor + (key == Up ? -1 : 1), 0, size - 1);
        if (key != '\n') return;
        if (page == Home) activate(homeItems[cursor].name);
        else if (page == Test) activate(testItems[cursor].name);
        else choose(options[cursor].first);
    }

    void handle(int key) {
        if (key == Quit) { quit = true; return; } // 终端中断或输入流结束
        if (key == Ignore) return;
        if (search) { commandKey(key); return; }
        if (key == '/') {
            search = true;
            query.clear();
            indexNotice.clear();
            commandIndex = 0;
            return;
        }
        if (key == EscapeKey) { back(); return; }
        if (page == Home && (key == 'q' || key == 'Q')) { quit = true; return; }
        if ((page == Test || page == Results) && (key == 'l' || key == 'L')) {
            toggleLock();
            return;
        }
        if (inForm()) { formKey(key); return; }
        if (page == Ledger) { ledgerKey(key); return; }
        if (page == Results) { resultKey(key); return; }
        if (page != People && page != Threads && page != UserQuery && page != SeatQuery) {
            menuKey(key);
            return;
        }
        if (key == 127 || key == 8) {
            if (!input.empty()) input.pop_back();
        } else if (key >= '0' && key <= '9' && input.size() < 9) input += char(key);
        else if (key == '\n') {
            int value = numberOf(input);
            if (input.empty() && page == People) value = people;
            if (input.empty() && page == Threads) value = min(threads, pendingPeople);
            enterNumber(value);
        }
    }

    void drawItems(const vector<Command>& items, int active) const {
        int total = int(items.size());
        bool compact = search || terminalRows() < 18;
        int limit = max(3, terminalRows() - 7);
        int first = clamp(active - limit / 2, 0, max(0,total-limit));
        int end = min(total, first+limit);
        for (int i=first; i<end; ++i) {
            const auto& item = items[i];
            bool heading = i == first || item.group != items[i-1].group;
            if (compact)
                cout << (heading ? item.group : "        ") << "  ";
            else if (heading)
                cout << (i == first ? "" : "\n") << "\033[1m" << item.group << "\033[0m\n";
            // 菜单标签都是汉字，每个汉字占两个终端列。
            int gap = max(2, 22 - int(item.label.size() / 3) * 2);
            cout << (i == active ? "\033[1;36m  > " : "    ")
                 << item.label << string(gap,' ') << "/" << item.name << "\033[0m\n";
        }
        if (total > limit) cout << "  " << active+1 << " / " << total << '\n';
    }

    void drawCommands() const {
        cout << "功能索引   /" << query << "\n\n";
        auto matches = matching();
        if (matches.empty()) cout << "无匹配功能\n";
        else drawItems(matches,commandIndex);
        if (!indexNotice.empty()) cout << indexNotice << '\n';
        cout << "\n输入筛选   ↑↓ 选择   回车确认   Esc 关闭";
    }

    void drawLock(bool enabled) const {
        cout << "互斥锁保护  " << (enabled ? "\033[1;32m[已开启]" : "\033[1;31m[已关闭]")
             << "\033[0m" << '\n';
    }

    void drawLedger() const {
        int count = int(ledger.size());
        int conflicts = int(count_if(ledger.begin(),ledger.end(),[](const Ticket& t){return t.conflict;}));
        cout << "累计出票 " << count << " 张    冲突 " << conflicts << " 人    按座位排列，冲突优先\n\n";
        int first = cursor / pageSize * pageSize;
        for (int i=first; i<min(first+pageSize,count); ++i) {
            const auto& t = ledger[i];
            if (t.conflict) cout << "\033[1;31m";
            else if (i == cursor) cout << "\033[1;36m";
            cout << (i==cursor ? "> " : "  ") << t.seat+1 << "号座  票号 " << t.number
                 << "  " << t.passengerName << "  " << tripText(services[ledgerTrain-1],{t.from,t.to})
                 << (t.conflict ? "  冲突" : t.boardedAt>=0 ? "  已验" : "  未验") << "\033[0m\n";
        }
        if (!count) { cout << "尚未售票"; return; }
        cout << "\n第 " << first/pageSize+1 << " / " << (count+pageSize-1)/pageSize << " 页\n";
        if (count>1) cout << "↑↓ 选行   ";
        if (count>pageSize) cout << "←→ 翻页   ";
        cout << "回车看同座";
    }

    void drawResults() const {
        const auto& c = race->counts;
        drawLock(race->useLock);
        cout << race->service.name << "    " << race->service.stops.size() << " 站    " << race->people << " 人    共 " << race->seats << " 个座位    "
             << race->threads << " 个线程";
        cout << "    " << fixed << setprecision(2) << race->milliseconds << " 毫秒";
        cout << (race->useLock ? "\n成功 " : "\n模拟出票 ") << c.sold << " 人    无票 "
             << race->people-c.sold << " 人    分段共用 " << c.reused << " 座    "
             << (c.oversold ? "\033[1;31m" : "\033[1;32m")
             << "重复售票 " << c.oversold << " 张\033[0m\n";
        cout << (c.sold ? "已存入 " : "本轮 ") << race->service.name << "   冲突 " << race->affected << " 人";
        if (race->presold) cout << "   本轮预售 " << race->presold << " 张";
        cout << "   /state 查车次   /tickets 查明细\n";
        if (race->mode == 1 && c.oversold)
            cout << "\033[1;31m开抢前余票 1 张    " << race->firstSeat << " 号座同时分给 "
                 << c.sold << " 人\033[0m\n";
        if (!c.sold) cout << "本轮无票，原记录保留。/reset " << counter->train << " 可单独重置本车\n";
        if (race->winner) cout << "开抢前余票 1 张    购票成功：用户" << race->winner << "  " << race->firstSeat << " 号座\n";
        cout << "\n  用户编号   乘车区间            结果    票号    座位号  同座核验\n";
        int first = cursor / pageSize * pageSize;
        if (rows.empty()) cout << "  无匹配订单\n";
        for (int i = first; i < min(first + pageSize, int(rows.size())); ++i) {
            bool conflict = c.conflictWith[rows[i]] != 0;
            if (conflict) cout << "\033[1;31m";
            else if (i == cursor) cout << "\033[1;36m";
            cout << (i == cursor ? "> " : "  ");
            race->printRow(rows[i]);
            cout << "\033[0m";
        }
        int pages = max(1, (int(rows.size()) + pageSize - 1) / pageSize);
        cout << "\n共 " << rows.size() << " 条    第 " << cursor/pageSize+1 << " / " << pages << " 页\n";
        if (!message.empty()) cout << message << '\n';
        if (rows.size() > 1) cout << "↑↓ 选行   ";
        if (pages > 1) cout << "←→ 翻页  ";
        if (!rows.empty() && !detailSeat && filterKind != 4) cout << "回车同座  ";
        cout << "L 切换后抢余票";
    }

    string title() const {
        switch (page) {
            case Home: return "主页";
            case Ledger: return "信息查询 / 累计出票明细 / " + services.at(ledgerTrain-1).name;
            case Buy: return "乘车服务 / 购票 / 车次";
            case Origin: return "乘车服务 / 购票 / 出发站";
            case Destination: return "乘车服务 / 购票 / 到达站";
            case Confirm: return "乘车服务 / 购票 / 确认";
            case Boarding: return "乘车服务 / 乘客验票";
            case State: return "信息查询 / 列车状态查询";
            case Lookup: return "信息查询 / 座位乘客查询";
            case Reset: return "演示数据 / 清空记录";
            case Test: return "并发实验 / 并发抢票测试";
            case People: return "并发实验 / 设置 / 购票人数";
            case Threads: return "并发实验 / 设置 / 线程数";
            case UserQuery: return "并发实验 / 本轮订单 / 查用户";
            case SeatQuery: return "并发实验 / 本轮订单 / 查座位";
            case Results: {
                string name = race->mode == 1 ? "末票" : race->mode == 2 ? "随机区间" : "全程抢票";
                string label = filterKind == 3 ? "用户 " + to_string(filterValue)
                             : filterKind == 4 ? "座位 " + to_string(filterValue)
                             : filterKind == 5 ? "已出票" : filterKind == 6 ? "分段共用"
                             : filterKind == 7 ? "冲突用户" : "全部订单";
                if (detailSeat) label = to_string(detailSeat) + " 号座";
                return "并发实验 / " + name + " / " + label;
            }
        }
        return "";
    }

    void drawMenu() const {
        switch (page) {
            case Home: drawItems(homeItems,cursor); break;
            case Buy: cout << "    车次  始发站    终点站   发车    到达     站数   座位数   全程余票\n"; break;
            case Origin: cout << counter->selectedService().name << "   发车时刻" << "\n\n"; break;
            case Destination: cout << counter->selectedService().name << "   " << counter->selectedService().stops[counter->trip.from].name << " 出发   到达时刻\n\n"; break;
            case Confirm: cout << counter->journey() << "   余票 "
                               << counter->selectedTrain().availableSeats(counter->trip.from, counter->trip.to).size()
                               << " 张\n\n"; break;
            case Test:
                drawLock(useLock);
                cout << "默认 G03    9 站    " << services[2].seats << " 个座位    " << people << " 人    " << threads << " 个线程\n\n";
                drawItems(testItems,cursor);
                cout << "\n指定车次：/full 3   /mix 4   /last 4   记录自动保存\n";
                break;
            default: break;
        }
        auto options = choices();
        for (int i = 0; i < int(options.size()); ++i)
            cout << (i == cursor ? "\033[1;36m  > " : "    ") << options[i].second << "\033[0m\n";
        if (!message.empty()) cout << "\n" << message << '\n';
        if (page == Buy && !counter->history.empty()) {
            cout << (counter->history.size()>5 ? "\n最近 5 张手动购票\n" : "\n手动购票记录\n");
            size_t n = counter->history.size();
            for (size_t i = n > 5 ? n-5 : 0; i < n; ++i) cout << counter->history[i] << '\n';
        }
        cout << "\n";
        if (page == Home || page == Test || options.size()>1) cout << "↑↓ 选择   ";
        cout << "回车确认";
        if (page == Test) cout << "   L 切换保护";
    }

    void drawNumber() const {
        if (page == People) cout << "购票人数（2 - 10000）    当前 " << people;
        if (page == Threads) cout << "线程数（1 - " << min(32,pendingPeople) << "）    当前 " << min(threads,pendingPeople);
        if (page == UserQuery) cout << "用户编号（" << race->firstUser << " - " << race->firstUser + race->people-1 << "）";
        if (page == SeatQuery) cout << "座位号（1 - " << race->seats << "）";
        if (!message.empty()) cout << "\n" << message;
        cout << "\n\n> " << input << "\n\n回车确认";
    }

    void draw() {
        pageSize = clamp(terminalRows() - 15, 2, 12);
        cout << "\033[H\033[2J\033[1mrailtest\033[0m   " << title() << "\n\n";
        if (search) { drawCommands(); cout << flush; return; }
        if (page == Ledger) drawLedger();
        else if (inForm()) drawForm();
        else if (page == Results) drawResults();
        else if (page == People || page == Threads || page == UserQuery || page == SeatQuery)
            drawNumber();
        else drawMenu();
        cout << (page == Results ? "  / 筛选与索引" : "   / 功能索引")
             << (page == Home ? "   Q 退出" : "   Esc 返回") << flush;
    }
};

int main(int argc, char* argv[]) {
    try {
        string option = argc > 1 ? argv[1] : "";
        bool interactive = argc == 1;
        Terminal terminal(interactive);
        if (interactive) {
            App app;
            while (!app.quit) {
                app.draw();
                app.handle(readKey());
            }
        } else if (argc == 2 && option == "--version") {
            cout << "railtest 1.4.0\n";
        } else if (argc == 2 && option == "--demo") {
            demo();
        } else if (argc == 2 && option == "--bench") {
            benchmark();
        } else if (argc == 2 && option == "--segments") {
            segmentTest();
        } else {
            cerr << "用法：railtest [--demo | --bench | --segments | --version]\n";
            return 1;
        }
    } catch (const exception& error) {
        cerr << "运行失败：" << error.what() << '\n';
        return 1;
    }
    return 0;
}
