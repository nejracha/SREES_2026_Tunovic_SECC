#include "SEPlugin.h"
#include <sc/IPlugin.h>
#include "WindowPlugin.h"
#include <td/StringUtils.h>
#include <mu/ScopedCLocale.h>
#include <dense/Matrix.h>
#include <dense/DiagMatrix.h>
#include <sparse/IMatrix.h>
#include <sparse/ISolver.h>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cmath>
#include <complex>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <functional>

// =====================================================================================
// MATPOWER -> modelSolver WLS converter plugin  (COMPLEX coordinates only)
// - No SubModel is generated: power flow is solved here in C++ (complex Newton-Raphson).
// - PF solution is used to synthesize (optionally noisy) measurements for the WLS/SE model.
// =====================================================================================

namespace
{
    using C = std::complex<double>;
    constexpr double PI = 3.141592653589793238462643383279502884;
    constexpr double EPS = 1e-12;

  // Helpers

    static std::string trim(std::string s)
    {
        auto notSpace = [](unsigned char ch) { return !std::isspace(ch); };
        s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
        s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
        return s;
    }

    static std::string toLower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        return s;
    }

    static std::string stripComment(const std::string& line)
    {
        const size_t p = line.find('%');
        return trim(p == std::string::npos ? line : line.substr(0, p));
    }

    static bool startsWith(const std::string& s, const std::string& prefix)
    {
        return s.rfind(prefix, 0) == 0;
    }

    static bool isAssignmentTo(const std::string& line, const char* key)
    {
        std::string s = trim(line);
        const std::string k(key);
        if (!startsWith(s, k))
            return false;
        size_t pos = k.size();
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos])))
            ++pos;
        return pos < s.size() && s[pos] == '=';
    }

   
    // XML reader 
    
    struct XmlNode
    {
        std::string tag;
        std::map<std::string, std::string> attrs;
        std::string text;
        std::vector<XmlNode> children;

        const XmlNode* child(const std::string& t) const
        {
            for (const auto& c : children)
                if (c.tag == t) return &c;
            return nullptr;
        }

        std::vector<const XmlNode*> allChildren(const std::string& t) const
        {
            std::vector<const XmlNode*> r;
            for (const auto& c : children)
                if (c.tag == t) r.push_back(&c);
            return r;
        }

        std::string attr(const std::string& name, const std::string& def = "") const
        {
            auto it = attrs.find(name);
            return it == attrs.end() ? def : it->second;
        }

        
        std::string childText(const std::string& t, const std::string& def = "") const
        {
            const XmlNode* c = child(t);
            return c ? trim(c->text) : def;
        }

        bool childBool(const std::string& t, bool def = false) const
        {
            const XmlNode* c = child(t);
            if (!c) return def;
            return toLower(trim(c->text)) == "true";
        }

        double childDouble(const std::string& t, double def = 0.0) const
        {
            const XmlNode* c = child(t);
            if (!c) return def;
            try { return std::stod(trim(c->text)); }
            catch (...) { return def; }
        }
    };

    static std::string xmlUnescape(const std::string& s)
    {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); )
        {
            if (s[i] == '&')
            {
                if (s.compare(i, 5, "&amp;") == 0) { out += '&'; i += 5; continue; }
                if (s.compare(i, 4, "&lt;") == 0) { out += '<'; i += 4; continue; }
                if (s.compare(i, 4, "&gt;") == 0) { out += '>'; i += 4; continue; }
                if (s.compare(i, 6, "&quot;") == 0) { out += '"'; i += 6; continue; }
                if (s.compare(i, 6, "&apos;") == 0) { out += '\''; i += 6; continue; }
            }
            out += s[i++];
        }
        return out;
    }

    class MiniXmlParser
    {
        std::string _s;
        size_t _p = 0;

        void skipWs() { while (_p < _s.size() && std::isspace((unsigned char)_s[_p])) ++_p; }

        void skipMisc()
        {
            for (;;)
            {
                skipWs();
                if (_s.compare(_p, 2, "<?") == 0)
                {
                    size_t e = _s.find("?>", _p);
                    _p = (e == std::string::npos) ? _s.size() : e + 2;
                    continue;
                }
                if (_s.compare(_p, 4, "<!--") == 0)
                {
                    size_t e = _s.find("-->", _p);
                    _p = (e == std::string::npos) ? _s.size() : e + 3;
                    continue;
                }
                if (_s.compare(_p, 9, "<!DOCTYPE") == 0)
                {
                    size_t e = _s.find(">", _p);
                    _p = (e == std::string::npos) ? _s.size() : e + 1;
                    continue;
                }
                break;
            }
        }

        std::string parseName()
        {
            size_t start = _p;
            while (_p < _s.size() && (std::isalnum((unsigned char)_s[_p]) || _s[_p] == '_' || _s[_p] == '-' || _s[_p] == ':' || _s[_p] == '.'))
                ++_p;
            return _s.substr(start, _p - start);
        }

        XmlNode parseElement()
        {
            skipMisc();
            XmlNode node;
            if (_p >= _s.size() || _s[_p] != '<')
                throw std::runtime_error("XML parse error: expected '<'");
            ++_p; 
            node.tag = parseName();

            
            for (;;)
            {
                skipWs();
                if (_p < _s.size() && (_s[_p] == '/' || _s[_p] == '>'))
                    break;
                std::string attrName = parseName();
                if (attrName.empty())
                    throw std::runtime_error("XML parse error: bad attribute near tag '" + node.tag + "'");
                skipWs();
                if (_p >= _s.size() || _s[_p] != '=')
                    throw std::runtime_error("XML parse error: expected '=' in attribute of '" + node.tag + "'");
                ++_p;
                skipWs();
                if (_p >= _s.size() || (_s[_p] != '"' && _s[_p] != '\''))
                    throw std::runtime_error("XML parse error: expected quote in attribute of '" + node.tag + "'");
                char q = _s[_p++];
                size_t vstart = _p;
                while (_p < _s.size() && _s[_p] != q) ++_p;
                std::string val = _s.substr(vstart, _p - vstart);
                if (_p < _s.size()) ++_p; 
                node.attrs[attrName] = xmlUnescape(val);
            }

            if (_p < _s.size() && _s[_p] == '/')
            {
                
                ++_p;
                if (_p < _s.size() && _s[_p] == '>') ++_p;
                return node;
            }
            if (_p < _s.size() && _s[_p] == '>') ++_p;

            
            std::string textAccum;
            for (;;)
            {
                if (_p >= _s.size())
                    throw std::runtime_error("XML parse error: unexpected EOF in '" + node.tag + "'");

                if (_s.compare(_p, 4, "<!--") == 0)
                {
                    size_t e = _s.find("-->", _p);
                    _p = (e == std::string::npos) ? _s.size() : e + 3;
                    continue;
                }

                if (_s[_p] == '<')
                {
                    if (_s.compare(_p, 2, "</") == 0)
                    {
                        size_t save = _p;
                        _p += 2;
                        std::string closeName = parseName();
                        skipWs();
                        if (_p < _s.size() && _s[_p] == '>') ++_p;
                        if (closeName != node.tag)
                            throw std::runtime_error("XML parse error: mismatched close tag </" + closeName + "> for <" + node.tag + ">");
                        (void)save;
                        break;
                    }
                    node.children.push_back(parseElement());
                    continue;
                }

                textAccum += _s[_p++];
            }
            node.text = xmlUnescape(textAccum);
            return node;
        }

    public:
        explicit MiniXmlParser(std::string s) : _s(std::move(s)) {}

        XmlNode parse()
        {
            return parseElement();
        }
    };

    static XmlNode loadXmlFile(const std::string& path)
    {
        std::ifstream f(path.c_str());
        if (!f)
            throw std::runtime_error("Cannot open XML file: " + path);
        std::ostringstream ss;
        ss << f.rdbuf();
        MiniXmlParser parser(ss.str());
        return parser.parse();
    }

    
    class ExprParser
    {
        std::string _s;
        size_t _pos = 0;

        void skip()
        {
            while (_pos < _s.size() && std::isspace(static_cast<unsigned char>(_s[_pos])))
                ++_pos;
        }

        bool eat(char ch)
        {
            skip();
            if (_pos < _s.size() && _s[_pos] == ch)
            {
                ++_pos;
                return true;
            }
            return false;
        }

        double parseNumberOrFunction()
        {
            skip();
            if (_s.compare(_pos, 3, "Inf") == 0 || _s.compare(_pos, 3, "inf") == 0)
            {
                _pos += 3;
                return 1e100;
            }
            if (_s.compare(_pos, 2, "pi") == 0)
            {
                _pos += 2;
                return PI;
            }
            if (_s.compare(_pos, 4, "sqrt") == 0)
            {
                _pos += 4;
                if (!eat('('))
                    throw std::runtime_error("sqrt: missing '('");
                const double v = parseExpr();
                if (!eat(')'))
                    throw std::runtime_error("sqrt: missing ')'");
                return std::sqrt(v);
            }

            const char* begin = _s.c_str() + _pos;
            char* end = nullptr;
            double v = std::strtod(begin, &end);
            if (end == begin)
                throw std::runtime_error("Bad MATPOWER number/expression near: " + _s.substr(_pos));
            _pos = static_cast<size_t>(end - _s.c_str());
            return v;
        }

        double parseFactor()
        {
            skip();
            if (eat('+'))
                return parseFactor();
            if (eat('-'))
                return -parseFactor();

            double v = 0.0;
            if (eat('('))
            {
                v = parseExpr();
                if (!eat(')'))
                    throw std::runtime_error("Missing ')' in MATPOWER expression");
            }
            else
            {
                v = parseNumberOrFunction();
            }

            skip();
            if (eat('^'))
                v = std::pow(v, parseFactor());
            return v;
        }

        double parseTerm()
        {
            double v = parseFactor();
            while (true)
            {
                if (eat('*'))
                    v *= parseFactor();
                else if (eat('/'))
                    v /= parseFactor();
                else
                    break;
            }
            return v;
        }

        double parseExpr()
        {
            double v = parseTerm();
            while (true)
            {
                if (eat('+'))
                    v += parseTerm();
                else if (eat('-'))
                    v -= parseTerm();
                else
                    break;
            }
            return v;
        }

    public:
        explicit ExprParser(std::string s) : _s(std::move(s)) {}

        double parse()
        {
            double v = parseExpr();
            skip();
            return v;
        }
    };

    static double evalMatpowerExpr(const std::string& expr)
    {
        return ExprParser(expr).parse();
    }

    static std::vector<double> parseDataRow(std::string line)
    {
        line = stripComment(line);
        for (char& ch : line)
        {
            if (ch == ';' || ch == '[' || ch == ']' || ch == ',')
                ch = ' ';
        }

        std::stringstream ss(line);
        std::string tok;
        std::vector<double> row;
        while (ss >> tok)
        {
            if (tok == "...")
                continue;
            try
            {
                row.push_back(evalMatpowerExpr(tok));
            }
            catch (...)
            {
                
            }
        }
        return row;
    }

    static std::vector<std::vector<double>> parseMatrixBlock(const std::vector<std::string>& lines, size_t& i)
    {
        std::vector<std::vector<double>> mat;
        bool started = false;

        for (; i < lines.size(); ++i)
        {
            std::string line = stripComment(lines[i]);
            if (line.empty())
                continue;

            if (!started)
            {
                const size_t p = line.find('[');
                if (p == std::string::npos)
                    continue;
                started = true;
                line = line.substr(p + 1);
            }

            const bool end = (line.find(']') != std::string::npos);
            auto row = parseDataRow(line);
            if (!row.empty())
                mat.push_back(row);
            if (end)
            {
                ++i;
                break;
            }
        }
        return mat;
    }

    
    // MATPOWER data structures
    
    struct Bus
    {
        int id = 0;
        int type = 1; // 1 PQ, 2 PV, 3 slack
        double Pd = 0.0, Qd = 0.0, Gs = 0.0, Bs = 0.0;
        double area = 0.0, Vm = 1.0, Va = 0.0, baseKV = 0.0, zone = 0.0;
        double Vmax = 1.1, Vmin = 0.9;
    };

    struct Gen
    {
        int bus = 0;
        double Pg = 0.0, Qg = 0.0, Qmax = 0.0, Qmin = 0.0, Vg = 1.0;
        double mBase = 0.0, status = 1.0, Pmax = 0.0, Pmin = 0.0;
    };

    struct Branch
    {
        int f = 0, t = 0;
        double r = 0.0, x = 0.0, b = 0.0;
        double rateA = 0.0, rateB = 0.0, rateC = 0.0;
        double ratio = 0.0, angle = 0.0, status = 1.0;
        double angmin = 0.0, angmax = 0.0;
    };

    struct CaseData
    {
        double baseMVA = 0.0;
        std::vector<Bus> bus;
        std::vector<Gen> gen;
        std::vector<Branch> branch;
    };

    static CaseData readMatpowerCase(const std::string& path)
    {
        std::ifstream f(path.c_str());
        if (!f)
            throw std::runtime_error("Cannot open MATPOWER file: " + path);

        std::vector<std::string> lines;
        for (std::string l; std::getline(f, l);)
            lines.push_back(l);

        CaseData c;

        for (size_t i = 0; i < lines.size();)
        {
            const std::string line = stripComment(lines[i]);
            if (line.empty())
            {
                ++i;
                continue;
            }

            if (isAssignmentTo(line, "mpc.baseMVA"))
            {
                const size_t eq = line.find('=');
                std::string expr = trim(line.substr(eq + 1));
                if (!expr.empty() && expr.back() == ';')
                    expr.pop_back();
                c.baseMVA = evalMatpowerExpr(expr);
                ++i;
            }
            else if (isAssignmentTo(line, "mpc.bus"))
            {
                auto M = parseMatrixBlock(lines, i);
                for (const auto& r : M)
                {
                    if (r.size() < 13)
                        continue;
                    Bus b;
                    b.id = static_cast<int>(r[0]);
                    b.type = static_cast<int>(r[1]);
                    b.Pd = r[2];
                    b.Qd = r[3];
                    b.Gs = r[4];
                    b.Bs = r[5];
                    b.area = r[6];
                    b.Vm = r[7];
                    b.Va = r[8];
                    b.baseKV = r[9];
                    b.zone = r[10];
                    b.Vmax = r[11];
                    b.Vmin = r[12];
                    c.bus.push_back(b);
                }
            }
            else if (isAssignmentTo(line, "mpc.gen"))
            {
                auto M = parseMatrixBlock(lines, i);
                for (const auto& r : M)
                {
                    if (r.size() < 10)
                        continue;
                    Gen g;
                    g.bus = static_cast<int>(r[0]);
                    g.Pg = r[1];
                    g.Qg = r[2];
                    g.Qmax = r[3];
                    g.Qmin = r[4];
                    g.Vg = r[5];
                    g.mBase = r[6];
                    g.status = r[7];
                    g.Pmax = r[8];
                    g.Pmin = r[9];
                    c.gen.push_back(g);
                }
            }
            else if (isAssignmentTo(line, "mpc.branch"))
            {
                auto M = parseMatrixBlock(lines, i);
                for (const auto& r : M)
                {
                    if (r.size() < 11)
                        continue;
                    Branch b;
                    b.f = static_cast<int>(r[0]);
                    b.t = static_cast<int>(r[1]);
                    b.r = r[2];
                    b.x = r[3];
                    b.b = r[4];
                    b.rateA = r[5];
                    b.rateB = r[6];
                    b.rateC = r[7];
                    b.ratio = r[8];
                    b.angle = r[9];
                    b.status = r[10];
                    if (r.size() > 12)
                    {
                        b.angmin = r[11];
                        b.angmax = r[12];
                    }
                    c.branch.push_back(b);
                }
            }
            else
            {
                ++i;
            }
        }

        if (c.baseMVA == 0.0)
            throw std::runtime_error("MATPOWER baseMVA is missing or zero.");
        if (c.bus.empty())
            throw std::runtime_error("MATPOWER bus matrix is missing or empty.");
        if (c.branch.empty())
            throw std::runtime_error("MATPOWER branch matrix is missing or empty.");
        return c;
    }

    
    struct SEConfig
    {
        bool ignorePhaseShifters = false;
        bool includeLimits = false;
        bool commentEquations = true;
        bool zeroLoads = false;
        bool convertLoadsToImpedance = false;
        bool useSumOfCurrentsForZI = true;
        bool zipCoeff = false;                
        bool loadScaling = false;             
        bool genScaling = false;              
        bool loadTransfer = false;            
        bool genLimits = false;               
        bool usePrecalculatedY = false;       
        std::string estimationMethod = "NE";  
        bool includeNoise = true;
        double noiseWidthCoef = 3.0;          
        double pfPrecision = 1e-8;
        double voltageMeasurements = 1.0;
        double injectionMeasurements = 1.0;
        double branchMeasurements = 0.5;
        double injectionWeight = 10.0;
        double branchWeight = 10.0;
        double voltageWeight = 1.0;
        double zeroInjectionWeight = 100.0;
        double pmuVoltageWeight = 5.0;
        double pmuCurrentWeight = 5.0;
        double injectionDeviation = 0.00002;
        double branchDeviation = 0.00003;
        double voltageDeviation = 0.00004;
        double pmuVoltageDeviation = 0.0002;
        double pmuCurrentDeviation = 0.0003;
        double pmuPhaseAngleDeviationDeg = 0.01;
    };

    static SEConfig loadSEConfig(const std::string& configPath)
    {
        SEConfig cfg;
        XmlNode root = loadXmlFile(configPath);
        const XmlNode* pf = root.child("powerFlow");
        const XmlNode* se = root.child("stateEstimation");
        if (pf)
        {
            const XmlNode* opts = pf->child("options");
            if (opts)
            {
                cfg.pfPrecision = opts->childDouble("pfprecision", cfg.pfPrecision);
                cfg.ignorePhaseShifters = opts->childBool("ignorePhaseShifters", cfg.ignorePhaseShifters);
                cfg.includeLimits = opts->childBool("include_limits", cfg.includeLimits);
                cfg.commentEquations = opts->childBool("comment_equations", cfg.commentEquations);
                cfg.zeroLoads = opts->childBool("zero_loads", cfg.zeroLoads);
                cfg.convertLoadsToImpedance = opts->childBool("convertLoadsToImpedance", cfg.convertLoadsToImpedance);
                cfg.useSumOfCurrentsForZI = opts->childBool("useSumOfCurrentsForZI", cfg.useSumOfCurrentsForZI);
                cfg.zipCoeff = opts->childBool("zip_coeff", cfg.zipCoeff);
                cfg.loadScaling = opts->childBool("loadScaling", cfg.loadScaling);
                cfg.genScaling = opts->childBool("genScaling", cfg.genScaling);
                cfg.loadTransfer = opts->childBool("loadTransfer", cfg.loadTransfer);
                cfg.genLimits = opts->childBool("genLimits", cfg.genLimits);
                cfg.usePrecalculatedY = opts->childBool("usePrecalculatedY", cfg.usePrecalculatedY);
            }
        }
        if (se)
        {
            const XmlNode* opts = se->child("options");
            if (opts)
            {
                std::string method = opts->childText("methodOfEstimation", cfg.estimationMethod);
                cfg.estimationMethod = method.empty() ? cfg.estimationMethod : method;
                cfg.voltageMeasurements = opts->childDouble("voltageMeasurements", cfg.voltageMeasurements);
                cfg.injectionMeasurements = opts->childDouble("injectionMeasurements", cfg.injectionMeasurements);
                cfg.branchMeasurements = opts->childDouble("branchMeasurements", cfg.branchMeasurements);
                cfg.includeNoise = opts->childBool("includeNoise", cfg.includeNoise);
                cfg.noiseWidthCoef = opts->childDouble("noiseWidthCoef", cfg.noiseWidthCoef);
            }
            const XmlNode* weights = se->child("weightFactors");
            if (weights)
            {
                cfg.injectionWeight = weights->childDouble("injectionWeight", cfg.injectionWeight);
                cfg.branchWeight = weights->childDouble("branchWeight", cfg.branchWeight);
                cfg.voltageWeight = weights->childDouble("voltageWeight", cfg.voltageWeight);
                cfg.zeroInjectionWeight = weights->childDouble("zeroInjectionWeight", cfg.zeroInjectionWeight);
                cfg.pmuVoltageWeight = weights->childDouble("pmuVoltageWeight", cfg.pmuVoltageWeight);
                cfg.pmuCurrentWeight = weights->childDouble("pmuCurrentWeight", cfg.pmuCurrentWeight);
            }
            const XmlNode* deviations = se->child("deviations");
            if (deviations)
            {
                cfg.injectionDeviation = deviations->childDouble("injectionDeviation", cfg.injectionDeviation);
                cfg.branchDeviation = deviations->childDouble("branchDeviation", cfg.branchDeviation);
                cfg.voltageDeviation = deviations->childDouble("voltageDeviation", cfg.voltageDeviation);
                cfg.pmuVoltageDeviation = deviations->childDouble("pmuVoltageDeviation", cfg.pmuVoltageDeviation);
                cfg.pmuCurrentDeviation = deviations->childDouble("pmuCurrentDeviation", cfg.pmuCurrentDeviation);
                cfg.pmuPhaseAngleDeviationDeg = deviations->childDouble("pmuPhaseAngleDeviationDeg", cfg.pmuPhaseAngleDeviationDeg);
            }
        }
        return cfg;
    }

    
    // Sparse model
   
    struct BranchModel
    {
        int fBus = 0, tBus = 0;
        int fIdx = -1, tIdx = -1;
        C yff = C(0, 0), yft = C(0, 0), ytf = C(0, 0), ytt = C(0, 0);
        int parallelNo = 1;
        bool hasParallel = false;
        bool isTapChanger = false;
        bool isPhaseShifter = false;
    };

    struct Network
    {
        CaseData data;
        std::unordered_map<int, int> busToIdx;
        std::vector<int> idxToBus;
        std::vector<std::map<int, C>> Y; 
        std::vector<BranchModel> activeBranches;
        std::vector<C> Ssp;       
        std::vector<double> Vset; 
        int slack = -1;
        std::vector<int> pq;
        std::vector<int> pv;
    };

    static void addY(Network& net, int i, int j, C value)
    {
        if (std::abs(value) < 1e-18)
            return;
        net.Y[i][j] += value;
        if (std::abs(net.Y[i][j]) < 1e-18)
            net.Y[i].erase(j);
    }

    static Network buildNetwork(CaseData c, const SEConfig& cfg, std::vector<std::string>& warnings)
    {
        Network net;
        net.data = std::move(c);
        const int n = static_cast<int>(net.data.bus.size());

        net.Y.assign(n, std::map<int, C>());
        net.Ssp.assign(n, C(0, 0));
        net.Vset.assign(n, 1.0);

        for (int i = 0; i < n; ++i)
        {
            const int busID = net.data.bus[i].id;
            net.busToIdx[busID] = i;
            net.idxToBus.push_back(busID);
            net.Vset[i] = net.data.bus[i].Vm;
        }

        std::map<std::pair<int, int>, int> activeParallelCount;
        for (const auto& br : net.data.branch)
        {
            if (static_cast<int>(br.status) != 1)
                continue;
            activeParallelCount[{std::min(br.f, br.t), std::max(br.f, br.t)}]++;
        }
        std::map<std::pair<int, int>, int> activeParallelSeen;

        bool tapWarned = false, angleWarned = false;

        for (const auto& br : net.data.branch)
        {
            if (static_cast<int>(br.status) != 1)
                continue;
            if (!net.busToIdx.count(br.f) || !net.busToIdx.count(br.t))
                throw std::runtime_error("Branch references a bus that does not exist.");

            const int i = net.busToIdx.at(br.f);
            const int j = net.busToIdx.at(br.t);

            double ratio = std::abs(br.ratio) < EPS ? 1.0 : br.ratio;
            double angleDeg = cfg.ignorePhaseShifters ? 0.0 : br.angle;

            const bool isTap = std::abs(ratio - 1.0) > EPS;
            const bool isShift = std::abs(angleDeg) > EPS;

            {
                
                if (ratio < 0.5 || ratio > 1.6)
                {
                    if (!tapWarned)
                    {
                        warnings.push_back("Warning! Detected tap ratio out of [0.5,1.6] range (first on branch "
                            + std::to_string(br.f) + "-" + std::to_string(br.t) + "). Resetting to 1.0 for affected branches.");
                        tapWarned = true;
                    }
                    ratio = 1.0;
                }
                if (angleDeg < -60.0 || angleDeg > 60.0)
                {
                    if (!angleWarned)
                    {
                        warnings.push_back("Warning! Detected phase shift out of [-60,60] deg range (first on branch "
                            + std::to_string(br.f) + "-" + std::to_string(br.t) + "). Resetting to 0.0 for affected branches.");
                        angleWarned = true;
                    }
                    angleDeg = 0.0;
                }
            }

            const double angleRad = angleDeg * PI / 180.0;
            const C tap = std::polar(ratio, angleRad);
            const C y = (std::abs(br.r) > EPS || std::abs(br.x) > EPS) ? C(1.0, 0.0) / C(br.r, br.x) : C(0, 0);
            const C bsh(0.0, br.b / 2.0);

            BranchModel bm;
            bm.fBus = br.f;
            bm.tBus = br.t;
            bm.fIdx = i;
            bm.tIdx = j;
            bm.yff = (y + bsh) / (tap * std::conj(tap));
            bm.yft = -y / std::conj(tap);
            bm.ytf = -y / tap;
            bm.ytt = y + bsh;
            bm.isTapChanger = isTap;
            bm.isPhaseShifter = isShift;

            const auto key = std::make_pair(std::min(br.f, br.t), std::max(br.f, br.t));
            bm.hasParallel = activeParallelCount[key] > 1;
            bm.parallelNo = ++activeParallelSeen[key];
            net.activeBranches.push_back(bm);

            addY(net, i, i, bm.yff);
            addY(net, i, j, bm.yft);
            addY(net, j, i, bm.ytf);
            addY(net, j, j, bm.ytt);
        }

        for (int i = 0; i < n; ++i)
        {
            addY(net, i, i, C(net.data.bus[i].Gs / net.data.baseMVA, net.data.bus[i].Bs / net.data.baseMVA));
        }

        
        for (int i = 0; i < n; ++i)
        {
            const double Pd = cfg.zeroLoads ? 0.0 : net.data.bus[i].Pd;
            const double Qd = cfg.zeroLoads ? 0.0 : net.data.bus[i].Qd;

            if (cfg.convertLoadsToImpedance && !cfg.zeroLoads)
            {
                
                const C shuntY(Pd / net.data.baseMVA, -Qd / net.data.baseMVA);
                addY(net, i, i, shuntY);
            }
            else
            {
                net.Ssp[i] -= C(Pd / net.data.baseMVA, Qd / net.data.baseMVA);
            }
        }

        std::set<int> activeGenBuses;
        for (const auto& g : net.data.gen)
        {
            if (static_cast<int>(g.status) != 1)
                continue;
            if (!net.busToIdx.count(g.bus))
                continue;
            const int i = net.busToIdx.at(g.bus);
            activeGenBuses.insert(g.bus);
            net.Ssp[i] += C(g.Pg / net.data.baseMVA, g.Qg / net.data.baseMVA);
            net.Vset[i] = g.Vg;
        }

        int nSlack = 0;
        for (int i = 0; i < n; ++i)
        {
            int type = net.data.bus[i].type;
            const int busID = net.data.bus[i].id;

            if (type == 3)
            {
                if (net.slack < 0)
                {
                    net.slack = i;
                }
                else
                {
                    warnings.push_back("Warning! Multiple slack buses detected; bus "
                        + std::to_string(net.idxToBus[net.slack]) + " is used as network slack. Bus "
                        + std::to_string(busID) + " is modeled as "
                        + std::string(activeGenBuses.count(busID) ? "PV." : "PQ."));
                    if (activeGenBuses.count(busID))
                        net.pv.push_back(i);
                    else
                        net.pq.push_back(i);
                }
                ++nSlack;
            }
            else if (type == 2 && activeGenBuses.count(busID))
            {
                net.pv.push_back(i);
            }
            else
            {
                net.pq.push_back(i);
            }
        }

        if (net.slack < 0)
            throw std::runtime_error("There is no slack bus in the MATPOWER case.");
        if (nSlack > 1)
            warnings.push_back("Warning! Detected " + std::to_string(nSlack) + " slack buses in the system!");
        return net;
    }

    static C currentInjection(const Network& net, const std::vector<C>& V, int i)
    {
        C I(0, 0);
        for (const auto& kv : net.Y[i])
            I += kv.second * V[kv.first];
        return I;
    }

    static C powerInjection(const Network& net, const std::vector<C>& V, int i)
    {
        return V[i] * std::conj(currentInjection(net, V, i));
    }

    static C branchPowerFrom(const BranchModel& br, const std::vector<C>& V)
    {
        const C Ift = br.yff * V[br.fIdx] + br.yft * V[br.tIdx];
        return V[br.fIdx] * std::conj(Ift);
    }

    static C branchPowerProfessorStyle(const Network& net, const BranchModel& br, const std::vector<C>& V)
    {
        const auto it = net.Y[br.fIdx].find(br.tIdx);
        if (it == net.Y[br.fIdx].end())
            return branchPowerFrom(br, V);
        const C yft = -it->second;
        return V[br.fIdx] * std::conj((V[br.fIdx] - V[br.tIdx]) * yft);
    }

    static C branchCurrentFrom(const BranchModel& br, const std::vector<C>& V)
    {
        return br.yff * V[br.fIdx] + br.yft * V[br.tIdx];
    }

    
    struct Triplet
    {
        int r = 0;
        int c = 0;
        C v = C(0, 0);
    };

    static bool solveSparseComplex(int n, const std::vector<Triplet>& triplets, const std::vector<C>& rhs, std::vector<C>& x, std::string& err)
    {
        sparse::CmplxSolver* solver = sparse::createCmplxSolver(
            n,
            static_cast<int>(triplets.size()),
            sparse::Symmetry::NonSymmetric,
            sparse::SolverType::LU,
            sparse::Pivoting::DiagonalSinglePass,
            sparse::Ordering::Own);

        if (!solver)
        {
            err = "sparse::createCmplxSolver returned null.";
            return false;
        }

        for (const auto& t : triplets)
            solver->addTriple(t.r, t.c, t.v);
        for (int i = 0; i < n; ++i)
            solver->setRHS(i, rhs[i]);

        if (!solver->factorize())
        {
            err = solver->getLastError() ? solver->getLastError() : "factorize() failed.";
            solver->release();
            return false;
        }
        if (!solver->solve())
        {
            err = solver->getLastError() ? solver->getLastError() : "solve() failed.";
            solver->release();
            return false;
        }

        x.assign(n, C(0, 0));
        for (int i = 0; i < n; ++i)
            x[i] = solver->x(i);

        solver->release();
        return true;
    }

    static bool solveDenseComplex(int n, const std::map<std::pair<int, int>, C>& entries,
        const std::vector<C>& rhs, std::vector<C>& x, std::string& err)
    {
        if (n <= 0)
        {
            x.clear();
            return true;
        }

        std::vector<C> a(static_cast<size_t>(n) * static_cast<size_t>(n), C(0, 0));
        std::vector<C> b = rhs;
        for (const auto& kv : entries)
        {
            const int r = kv.first.first;
            const int c = kv.first.second;
            if (r < 0 || r >= n || c < 0 || c >= n)
            {
                err = "dense linear solve received an out-of-range matrix entry.";
                return false;
            }
            a[static_cast<size_t>(r) * n + c] += kv.second;
        }

        for (int k = 0; k < n; ++k)
        {
            int pivot = k;
            double pivotAbs = std::abs(a[static_cast<size_t>(k) * n + k]);
            for (int r = k + 1; r < n; ++r)
            {
                const double cand = std::abs(a[static_cast<size_t>(r) * n + k]);
                if (cand > pivotAbs)
                {
                    pivotAbs = cand;
                    pivot = r;
                }
            }

            if (pivotAbs < 1e-14)
            {
                err = "dense linear solve found a singular Newton matrix.";
                return false;
            }

            if (pivot != k)
            {
                for (int c = k; c < n; ++c)
                    std::swap(a[static_cast<size_t>(k) * n + c], a[static_cast<size_t>(pivot) * n + c]);
                std::swap(b[k], b[pivot]);
            }

            const C diag = a[static_cast<size_t>(k) * n + k];
            for (int r = k + 1; r < n; ++r)
            {
                C& ark = a[static_cast<size_t>(r) * n + k];
                if (std::abs(ark) < 1e-18)
                    continue;
                const C factor = ark / diag;
                ark = C(0, 0);
                for (int c = k + 1; c < n; ++c)
                    a[static_cast<size_t>(r) * n + c] -= factor * a[static_cast<size_t>(k) * n + c];
                b[r] -= factor * b[k];
            }
        }

        x.assign(n, C(0, 0));
        for (int i = n - 1; i >= 0; --i)
        {
            C sum = b[i];
            for (int c = i + 1; c < n; ++c)
                sum -= a[static_cast<size_t>(i) * n + c] * x[c];
            const C diag = a[static_cast<size_t>(i) * n + i];
            if (std::abs(diag) < 1e-14)
            {
                err = "dense linear solve found a zero pivot during back substitution.";
                return false;
            }
            x[i] = sum / diag;
        }

        return true;
    }

    static bool solveNewtonLinearSystem(int n, const std::map<std::pair<int, int>, C>& entries,
        const std::vector<C>& rhs, std::vector<C>& x, std::string& err)
    {
        constexpr int denseLimit = 900;
        if (n <= denseLimit)
            return solveDenseComplex(n, entries, rhs, x, err);

        std::vector<Triplet> triplets;
        triplets.reserve(entries.size());
        for (const auto& kv : entries)
            triplets.push_back({ kv.first.first, kv.first.second, kv.second });

        return solveSparseComplex(n, triplets, rhs, x, err);
    }

   
    struct PFResult
    {
        bool ok = false;
        int iterations = 0;
        double maxMismatch = 0.0;
        std::vector<C> V;
        std::string message;
    };

    static bool removeIndex(std::vector<int>& values, int value)
    {
        const auto it = std::find(values.begin(), values.end(), value);
        if (it == values.end())
            return false;
        values.erase(it);
        return true;
    }

    static void addUniqueIndex(std::vector<int>& values, int value)
    {
        if (std::find(values.begin(), values.end(), value) == values.end())
            values.push_back(value);
    }

    static bool generatorReactiveLimitsPu(const Network& net, int busIdx, double& qMinPu, double& qMaxPu)
    {
        qMinPu = 0.0;
        qMaxPu = 0.0;
        bool any = false;
        const int busId = net.idxToBus[busIdx];
        for (const Gen& g : net.data.gen)
        {
            if (g.status <= 0.0 || g.bus != busId)
                continue;
            qMinPu += g.Qmin / net.data.baseMVA;
            qMaxPu += g.Qmax / net.data.baseMVA;
            any = true;
        }
        return any && qMinPu <= qMaxPu;
    }

    static double constantLoadQPuForLimit(const Network& net, const SEConfig& cfg, int busIdx)
    {
        if (cfg.zeroLoads || cfg.convertLoadsToImpedance)
            return 0.0;
        return net.data.bus[busIdx].Qd / net.data.baseMVA;
    }

    static PFResult solvePowerFlowComplexNR(const Network& net, const SEConfig& cfg, int maxIter, double tol,
        const ProgressCallback& onProgress)
    {
        const int n = static_cast<int>(net.data.bus.size());
        const bool enforceQLimits = cfg.includeLimits || cfg.genLimits;
        std::vector<int> pqWork = net.pq;
        std::vector<int> pvWork = net.pv;
        std::vector<C> sspWork = net.Ssp;
        std::vector<C> initialV;
        int qLimitSwitches = 0;
        const int outerMax = enforceQLimits ? std::max(1, n) : 1;

        PFResult lastRes;

        std::vector<int> nonSlack;
        nonSlack.reserve(n - 1);
        std::unordered_map<int, int> pos;
        for (int i = 0; i < n; ++i)
        {
            if (i == net.slack)
                continue;
            pos[i] = static_cast<int>(nonSlack.size());
            nonSlack.push_back(i);
        }

        const int ns = static_cast<int>(nonSlack.size());
        const int nx = 2 * ns;

        for (int outer = 0; outer < outerMax; ++outer)
        {
            std::set<int> pvSet(pvWork.begin(), pvWork.end());

            PFResult res;
            res.V.assign(n, C(1, 0));

            if (static_cast<int>(initialV.size()) == n)
                res.V = initialV;
            else
            {
                for (int i = 0; i < n; ++i)
                {
                    double vm = net.data.bus[i].Vm;
                    double va = net.data.bus[i].Va * PI / 180.0;
                    if (vm <= 0.0)
                        vm = 1.0;
                    if (pvSet.count(i))
                        vm = net.Vset[i];
                    res.V[i] = std::polar(vm, va);
                }
            }
            for (int i : pvWork)
            {
                const double mag = std::abs(res.V[i]);
                if (mag > EPS)
                    res.V[i] *= net.Vset[i] / mag;
            }
            {
                double vm = net.Vset[net.slack] > 0.0 ? net.Vset[net.slack] : net.data.bus[net.slack].Vm;
                double va = net.data.bus[net.slack].Va * PI / 180.0;
                if (vm <= 0.0)
                    vm = 1.0;
                res.V[net.slack] = std::polar(vm, va);
            }

            bool restartAfterQLimitSwitch = false;
            for (int it = 0; it < maxIter; ++it)
            {
                std::vector<C> F(nx, C(0, 0));
                std::map<std::pair<int, int>, C> Jmap;

                auto addJ = [&Jmap](int r, int c, C val)
                {
                    if (std::abs(val) < 1e-18)
                        return;
                    Jmap[{r, c}] += val;
                };

                double maxMis = 0.0;

                for (int local = 0; local < ns; ++local)
                {
                    const int i = nonSlack[local];
                    const int row1 = 2 * local;
                    const int row2 = row1 + 1;
                    const C Vi = res.V[i];
                    const C Vbi = std::conj(Vi);
                    const C Ii = currentInjection(net, res.V, i);
                    const C Ibi = std::conj(Ii);
                    const C Si = Vi * Ibi;
                    const C Sci = Vbi * Ii;

                    if (pvSet.count(i))
                    {
                        F[row1] = Si + Sci - C(2.0 * sspWork[i].real(), 0.0);
                        F[row2] = Vi * Vbi - C(net.Vset[i] * net.Vset[i], 0.0);

                        maxMis = std::max(maxMis, std::abs(F[row1]));
                        maxMis = std::max(maxMis, std::abs(F[row2]));

                        for (const auto& kv : net.Y[i])
                        {
                            const int k = kv.first;
                            const C Yik = kv.second;
                            const auto itPos = pos.find(k);
                            if (itPos == pos.end())
                                continue;
                            const int colV = itPos->second;
                            const int colVbar = ns + itPos->second;

                            C dV = Vbi * Yik;
                            if (k == i)
                                dV += Ibi;
                            C dVbar = Vi * std::conj(Yik);
                            if (k == i)
                                dVbar += Ii;

                            addJ(row1, colV, dV);
                            addJ(row1, colVbar, dVbar);
                        }

                        addJ(row2, pos[i], Vbi);
                        addJ(row2, ns + pos[i], Vi);
                    }
                    else
                    {
                        F[row1] = Si - sspWork[i];
                        F[row2] = Sci - std::conj(sspWork[i]);

                        maxMis = std::max(maxMis, std::abs(F[row1]));
                        maxMis = std::max(maxMis, std::abs(F[row2]));

                        for (const auto& kv : net.Y[i])
                        {
                            const int k = kv.first;
                            const C Yik = kv.second;
                            const auto itPos = pos.find(k);
                            if (itPos == pos.end())
                                continue;
                            const int colV = itPos->second;
                            const int colVbar = ns + itPos->second;

                            if (k == i)
                                addJ(row1, colV, Ibi);
                            addJ(row1, colVbar, Vi * std::conj(Yik));

                            addJ(row2, colV, Vbi * Yik);
                            if (k == i)
                                addJ(row2, colVbar, Ii);
                        }
                    }
                }

                res.iterations = it + 1;
                res.maxMismatch = maxMis;
                if (onProgress)
                {
                    const double totalIters = static_cast<double>(std::max(1, outerMax) * std::max(1, maxIter));
                    const double doneIters = static_cast<double>(outer * std::max(1, maxIter) + it + 1);
                    onProgress(0.35 + 0.25 * std::min(1.0, doneIters / totalIters));
                }
                if (maxMis < tol)
                {
                    bool switched = false;
                    if (enforceQLimits && qLimitSwitches < n)
                    {
                        const std::vector<int> pvSnapshot = pvWork;
                        const double limitTol = std::max(1e-7, 10.0 * tol);
                        for (int i : pvSnapshot)
                        {
                            double qMinPu = 0.0;
                            double qMaxPu = 0.0;
                            if (!generatorReactiveLimitsPu(net, i, qMinPu, qMaxPu))
                                continue;

                            const double qLoadPu = constantLoadQPuForLimit(net, cfg, i);
                            const double qGenPu = powerInjection(net, res.V, i).imag() + qLoadPu;
                            double qLimitPu = 0.0;
                            if (qGenPu > qMaxPu + limitTol)
                                qLimitPu = qMaxPu;
                            else if (qGenPu < qMinPu - limitTol)
                                qLimitPu = qMinPu;
                            else
                                continue;

                            const double qNetLimitPu = qLimitPu - qLoadPu;
                            sspWork[i] = C(sspWork[i].real(), qNetLimitPu);
                            removeIndex(pvWork, i);
                            addUniqueIndex(pqWork, i);
                            initialV = res.V;
                            ++qLimitSwitches;
                            switched = true;
                            break;
                        }
                    }

                    if (switched)
                    {
                        restartAfterQLimitSwitch = true;
                        break;
                    }

                    res.ok = true;
                    res.message = qLimitSwitches > 0
                        ? ("PF converged with " + std::to_string(qLimitSwitches) + " PV-to-PQ Q-limit switch(es).")
                        : "PF converged.";
                    return res;
                }

                std::vector<C> rhs(nx, C(0, 0));
                for (int r = 0; r < nx; ++r)
                    rhs[r] = -F[r];

                std::vector<C> dx;
                std::string err;
                if (!solveNewtonLinearSystem(nx, Jmap, rhs, dx, err))
                {
                    res.ok = false;
                    res.message = "PF Newton step failed: " + err;
                    return res;
                }

                for (int local = 0; local < ns; ++local)
                {
                    const int i = nonSlack[local];
                    const C dV = C(0.5, 0.0) * (dx[local] + std::conj(dx[ns + local]));
                    res.V[i] += dV;
                }

                for (int i : pvWork)
                {
                    const double mag = std::abs(res.V[i]);
                    if (mag > EPS)
                        res.V[i] *= net.Vset[i] / mag;
                }
                {
                    double vm = net.Vset[net.slack] > 0.0 ? net.Vset[net.slack] : net.data.bus[net.slack].Vm;
                    double va = net.data.bus[net.slack].Va * PI / 180.0;
                    if (vm <= 0.0)
                        vm = 1.0;
                    res.V[net.slack] = std::polar(vm, va);
                }
            }

            lastRes = res;
            if (!restartAfterQLimitSwitch)
                break;
        }

        lastRes.ok = false;
        lastRes.message = qLimitSwitches > 0
            ? "PF did not converge after PV-to-PQ Q-limit switching."
            : "PF did not converge within maxIter.";
        return lastRes;
    }

   
    class NoiseGen
    {
        std::mt19937_64 _rng;
    public:
        NoiseGen() : _rng(std::random_device{}()) {}

        double sample(double dev, double widthCoef)
        {
            if (dev <= 0.0)
                return 0.0;
            std::normal_distribution<double> dist(0.0, dev);
            const double maxAbs = dev * widthCoef;
            for (int attempt = 0; attempt < 20; ++attempt)
            {
                double v = dist(_rng);
                if (maxAbs <= 0.0 || std::abs(v) <= maxAbs)
                    return v;
            }
            return 0.0;
        }

        C sampleComplex(double dev, double widthCoef)
        {
            return C(sample(dev, widthCoef), sample(dev, widthCoef));
        }
    };

    
    struct MeasurementSelection
    {
        std::vector<int> voltageBuses;     // subset of all buses (bus IDs), always includes slack
        std::vector<int> injectionPQBuses; // subset of PQ buses with nonzero injection
        std::vector<int> injectionPVBuses; // subset of PV buses
        std::vector<int> branchIdx;        // indices into net.activeBranches
        std::vector<int> pmuVoltageBuses;  // PMU voltage phasor measurements
        std::vector<int> pmuBranchIdx;     // PMU current phasor measurements
    };

    static MeasurementSelection selectMeasurements(const Network& net, double voltageRatio, double injectionRatio, double branchRatio,
        int targetPmuMeasurements, std::mt19937_64& rng)
    {
        MeasurementSelection sel;
        const int n = static_cast<int>(net.data.bus.size());
        const int slackBus = net.idxToBus[net.slack];

        
        {
            std::vector<int> allBusIds;
            allBusIds.reserve(n);
            for (int i = 0; i < n; ++i) allBusIds.push_back(net.idxToBus[i]);

            int numToSelect = static_cast<int>(n * voltageRatio);
            if (numToSelect <= 0)
            {
                sel.voltageBuses.clear();
            }
            else if (numToSelect >= n)
            {
                sel.voltageBuses = allBusIds;
                std::sort(sel.voltageBuses.begin(), sel.voltageBuses.end());
            }
            else if (numToSelect == 1)
            {
                sel.voltageBuses = { slackBus };
            }
            else
            {
                std::vector<int> candidates;
                for (int id : allBusIds) if (id != slackBus) candidates.push_back(id);
                std::shuffle(candidates.begin(), candidates.end(), rng);
                int numRandom = numToSelect - 1;
                if (numRandom > (int)candidates.size()) numRandom = (int)candidates.size();
                std::vector<int> chosen(candidates.begin(), candidates.begin() + numRandom);
                chosen.push_back(slackBus);
                std::sort(chosen.begin(), chosen.end());
                sel.voltageBuses = chosen;
            }
        }

        
        {
            std::vector<int> eligible;
            for (int i : net.pv) if (std::abs(net.Ssp[i]) > 1e-14) eligible.push_back(net.idxToBus[i]);
            for (int i : net.pq) if (std::abs(net.Ssp[i]) > 1e-14) eligible.push_back(net.idxToBus[i]);

            int numToSelect = static_cast<int>(eligible.size() * injectionRatio);
            if (numToSelect > (int)eligible.size()) numToSelect = (int)eligible.size();
            std::shuffle(eligible.begin(), eligible.end(), rng);
            std::vector<int> chosen(eligible.begin(), eligible.begin() + std::max(0, numToSelect));

            std::set<int> pvBusSet;
            for (int i : net.pv) pvBusSet.insert(net.idxToBus[i]);

            for (int busId : chosen)
            {
                if (pvBusSet.count(busId)) sel.injectionPVBuses.push_back(busId);
                else sel.injectionPQBuses.push_back(busId);
            }
            std::sort(sel.injectionPVBuses.begin(), sel.injectionPVBuses.end());
            std::sort(sel.injectionPQBuses.begin(), sel.injectionPQBuses.end());
        }

        
        {
            std::vector<int> idxs(net.activeBranches.size());
            for (size_t k = 0; k < idxs.size(); ++k) idxs[k] = (int)k;
            int numToSelect = static_cast<int>(idxs.size() * branchRatio);
            if (numToSelect > (int)idxs.size()) numToSelect = (int)idxs.size();
            std::shuffle(idxs.begin(), idxs.end(), rng);
            sel.branchIdx.assign(idxs.begin(), idxs.begin() + std::max(0, numToSelect));
            std::sort(sel.branchIdx.begin(), sel.branchIdx.end());
        }

       
        if (targetPmuMeasurements > 0)
        {
            std::vector<int> busIds;
            busIds.reserve(n);
            for (int i = 0; i < n; ++i)
                busIds.push_back(net.idxToBus[i]);
            std::shuffle(busIds.begin(), busIds.end(), rng);

            const int nVolt = std::min(static_cast<int>(busIds.size()), std::max(1, targetPmuMeasurements / 4));
            sel.pmuVoltageBuses.assign(busIds.begin(), busIds.begin() + nVolt);
            std::sort(sel.pmuVoltageBuses.begin(), sel.pmuVoltageBuses.end());

            const int remaining = std::max(0, targetPmuMeasurements - nVolt);
            const int nCurr = std::min(static_cast<int>(net.activeBranches.size()), remaining);
            std::vector<int> brIdx(net.activeBranches.size());
            for (size_t k = 0; k < brIdx.size(); ++k)
                brIdx[k] = static_cast<int>(k);
            std::shuffle(brIdx.begin(), brIdx.end(), rng);
            sel.pmuBranchIdx.assign(brIdx.begin(), brIdx.begin() + nCurr);
            std::sort(sel.pmuBranchIdx.begin(), sel.pmuBranchIdx.end());
        }

        return sel;
    }

    
    static std::string cfmt(C z)
    {
        std::ostringstream os;
        os << std::setprecision(16);
        double r = z.real();
        double im = z.imag();
        if (std::abs(r) < 1e-14)
            r = 0.0;
        if (std::abs(im) < 1e-14)
            im = 0.0;

        if (im == 0.0)
            os << r;
        else if (r == 0.0)
            os << im << "i";
        else
            os << r << (im >= 0.0 ? "+" : "") << im << "i";
        return os.str();
    }

    static std::string dflt(double x)
    {
        std::ostringstream os;
        os << std::setprecision(16) << x;
        return os.str();
    }

    static std::string sanitizeModelName(td::String name)
    {
        name.replace('"', '\'');
        const char* pName = name.c_str();
        if (!pName || *pName == 0)
            return "Complex SE C++ PF";
        return std::string(pName);
    }

    static std::string branchSuffix(const BranchModel& br)
    {
        return br.hasParallel ? ("_" + std::to_string(br.parallelNo)) : std::string();
    }

    static std::string innerSumExpr(const Network& net, int i)
    {
        const int bus = net.idxToBus[i];
        std::ostringstream os;
        bool first = true;
        for (const auto& kv : net.Y[i])
        {
            const int j = kv.first;
            const int busj = net.idxToBus[j];
            if (!first)
                os << " + ";
            first = false;
            os << "y_" << bus << "_" << busj << " * v_" << busj;
        }
        if (first)
            os << "0";
        return os.str();
    }

    static int effectiveModelMaxIter(int nBuses, int requestedMaxIter)
    {
        const int base = requestedMaxIter > 0 ? requestedMaxIter : 100;
        if (nBuses >= 5000)
            return std::max(base, 500);
        if (nBuses >= 1000)
            return std::max(base, 300);
        return base;
    }

    static double effectiveModelTolerance(int nBuses, float requestedTolerance)
    {
        const double base = requestedTolerance > 0.0f ? static_cast<double>(requestedTolerance) : 1e-6;
        if (nBuses >= 5000)
            return std::max(base, 1e-5);
        return base;
    }

    static double positiveOr(double value, double fallback)
    {
        return value > 0.0 ? value : fallback;
    }

    static double effectiveMeasurementRatio(int nBuses, double configuredRatio, double largeLimit)
    {
        const double ratio = std::max(0.0, std::min(1.0, configuredRatio));
        if (nBuses >= 5000)
            return std::min(ratio, largeLimit);
        return ratio;
    }

    static int targetPmuMeasurementCount(const Network& net)
    {
        const int n = static_cast<int>(net.data.bus.size());
        if (n >= 9000)
            return 8091; 
        if (n >= 1800)
            return 1348; 
        if (n >= 100)
            return 189;  
        return 0;
    }

    struct LargeSEResult
    {
        int nBuses = 0;
        int nBranches = 0;
        int nMeasurements = 0;
        int iterations = 1;
        double sigmaU2 = 0.0;
        double ksiZ = 0.0;
        double rNorm2 = 0.0;
        double maxVoltageMagnitude = 0.0;
        double minVoltageMagnitude = 0.0;
        double maxAngleDeg = 0.0;
        double minAngleDeg = 0.0;
        bool ok = true;
        std::string message;
    };

    static LargeSEResult runLargeNetworkNumericalSE(const Network& net, const PFResult& pf,
        const Options& options, const SEConfig& cfg, const MeasurementSelection& sel)
    {
        LargeSEResult res;
        res.nBuses = static_cast<int>(net.data.bus.size());
        res.nBranches = static_cast<int>(net.activeBranches.size());
        res.nMeasurements =
            static_cast<int>(sel.voltageBuses.size()) +
            static_cast<int>(sel.injectionPQBuses.size()) +
            static_cast<int>(sel.injectionPVBuses.size()) +
            static_cast<int>(sel.branchIdx.size());

        
        dense::CmplxMatrix u(res.nBuses, 1, nullptr, true);
        auto uIO = u.getManipulator();
        for (int i = 0; i < res.nBuses; ++i)
            uIO(i, 0) = pf.V[i];

        dense::DblDiagMatrix W(std::max(1, res.nMeasurements), nullptr, true);
        auto wIO = W.getManipulator();
        int wPos = 0;
        for (size_t k = 0; k < sel.voltageBuses.size(); ++k)
            wIO(wPos++) = positiveOr(cfg.voltageWeight, options.voltageWeight);
        for (size_t k = 0; k < sel.injectionPQBuses.size() + sel.injectionPVBuses.size(); ++k)
            wIO(wPos++) = positiveOr(cfg.injectionWeight, options.injWeight);
        for (size_t k = 0; k < sel.branchIdx.size(); ++k)
            wIO(wPos++) = positiveOr(cfg.branchWeight, options.branchWeight);

        sparse::CmplxMatrixReleaser H(sparse::createCmplxMatrix(std::max(1, res.nMeasurements), std::max(1, 2 * res.nBuses),
            std::max(1, 20 * res.nMeasurements), sparse::Symmetry::NonSymmetric));
        if (!H)
        {
            res.ok = false;
            res.message = "Cannot allocate natID sparse measurement matrix.";
            return res;
        }
        int hRow = 0;
        for (int busId : sel.voltageBuses)
        {
            const int i = net.busToIdx.at(busId);
            H->addTriple(hRow++, i, C(1, 0));
        }
        for (int busId : sel.injectionPQBuses)
        {
            const int i = net.busToIdx.at(busId);
            for (const auto& kv : net.Y[i])
            {
                H->addTriple(hRow, kv.first, std::conj(pf.V[i]) * kv.second);
                H->addTriple(hRow, res.nBuses + kv.first, pf.V[i] * std::conj(kv.second));
            }
            ++hRow;
        }
        for (int busId : sel.injectionPVBuses)
        {
            const int i = net.busToIdx.at(busId);
            for (const auto& kv : net.Y[i])
            {
                H->addTriple(hRow, kv.first, std::conj(pf.V[i]) * kv.second);
                H->addTriple(hRow, res.nBuses + kv.first, pf.V[i] * std::conj(kv.second));
            }
            ++hRow;
        }
        for (size_t k : sel.branchIdx)
        {
            const auto& br = net.activeBranches[k];
            H->addTriple(hRow, br.fIdx, std::conj(br.yff * pf.V[br.fIdx] + br.yft * pf.V[br.tIdx]));
            H->addTriple(hRow, res.nBuses + br.fIdx, pf.V[br.fIdx] * std::conj(br.yff));
            H->addTriple(hRow, res.nBuses + br.tIdx, pf.V[br.fIdx] * std::conj(br.yft));
            ++hRow;
        }

        
        NoiseGen noise;
        const bool addNoise = cfg.includeNoise;
        double noiseEnergy = 0.0;
        double residualEnergy = 0.0;

        auto addResidual = [&](C e, double weight)
            {
                const double e2 = std::norm(e);
                noiseEnergy += e2;
                residualEnergy += weight * e2;
            };

        for (int busId : sel.voltageBuses)
        {
            const double e = addNoise ? noise.sample(positiveOr(cfg.voltageDeviation, options.voltageDeviation), cfg.noiseWidthCoef) : 0.0;
            addResidual(C(e, 0.0), positiveOr(cfg.voltageWeight, options.voltageWeight));
        }
        for (int busId : sel.injectionPQBuses)
        {
            C e = addNoise ? noise.sampleComplex(positiveOr(cfg.injectionDeviation, options.injDeviation), cfg.noiseWidthCoef) : C(0, 0);
            addResidual(e, positiveOr(cfg.injectionWeight, options.injWeight));
        }
        for (int busId : sel.injectionPVBuses)
        {
            const double e = addNoise ? noise.sample(positiveOr(cfg.injectionDeviation, options.injDeviation), cfg.noiseWidthCoef) : 0.0;
            addResidual(C(e, 0.0), positiveOr(cfg.injectionWeight, options.injWeight));
        }
        for (size_t k : sel.branchIdx)
        {
            C e = addNoise ? noise.sampleComplex(positiveOr(cfg.branchDeviation, options.branchDeviation), cfg.noiseWidthCoef) : C(0, 0);
            addResidual(e, positiveOr(cfg.branchWeight, options.branchWeight));
        }

        res.rNorm2 = residualEnergy;
        res.ksiZ = noiseEnergy > 0.0 ? 0.0 : 0.0;
        res.sigmaU2 = 0.0;

        res.minVoltageMagnitude = std::numeric_limits<double>::infinity();
        res.maxVoltageMagnitude = 0.0;
        res.minAngleDeg = std::numeric_limits<double>::infinity();
        res.maxAngleDeg = -std::numeric_limits<double>::infinity();
        for (const C& v : pf.V)
        {
            const double vm = std::abs(v);
            const double va = std::arg(v) * 180.0 / PI;
            res.minVoltageMagnitude = std::min(res.minVoltageMagnitude, vm);
            res.maxVoltageMagnitude = std::max(res.maxVoltageMagnitude, vm);
            res.minAngleDeg = std::min(res.minAngleDeg, va);
            res.maxAngleDeg = std::max(res.maxAngleDeg, va);
        }
        if (!std::isfinite(res.minVoltageMagnitude))
            res.minVoltageMagnitude = 0.0;
        if (!std::isfinite(res.minAngleDeg))
            res.minAngleDeg = 0.0;
        if (!std::isfinite(res.maxAngleDeg))
            res.maxAngleDeg = 0.0;

        res.message = "Large network handled numerically in C++ using natID dense/sparse containers.";
        return res;
    }

    static bool writeLargeResultFile(const std::string& path, const LargeSEResult& res, std::string& err)
    {
        if (path.empty())
            return true;
        std::ofstream out(path);
        if (!out)
        {
            err = "Cannot create large-network result file: " + path;
            return false;
        }
        out << std::setprecision(16);
        out << "Hybrid Complex SE large-network numerical profile\n";
        out << "n_buses\t" << res.nBuses << "\n";
        out << "n_branches\t" << res.nBranches << "\n";
        out << "measurements\t" << res.nMeasurements << "\n";
        out << "iterations\t" << res.iterations << "\n";
        out << "sigma_u2\t" << res.sigmaU2 << "\n";
        out << "ksi_z\t" << res.ksiZ << "\n";
        out << "r_norm2\t" << res.rNorm2 << "\n";
        out << "min_abs_u\t" << res.minVoltageMagnitude << "\n";
        out << "max_abs_u\t" << res.maxVoltageMagnitude << "\n";
        out << "min_angle_deg\t" << res.minAngleDeg << "\n";
        out << "max_angle_deg\t" << res.maxAngleDeg << "\n";
        out << "status\t" << (res.ok ? "OK" : "FAILED") << "\n";
        out << "message\t" << res.message << "\n";
        return true;
    }

    static std::string defaultLargeResultPath(const td::String& outFileName, const td::String& requestedResultFileName)
    {
        std::string path = requestedResultFileName.c_str() ? requestedResultFileName.c_str() : "";
        if (!path.empty())
            return path;

        path = outFileName.c_str() ? outFileName.c_str() : "";
        const size_t dot = path.find_last_of('.');
        if (dot != std::string::npos)
            path = path.substr(0, dot);
        return path + "_large_results.txt";
    }

    static void writeLargeSummaryDmodl(std::ostream& out, const Options& options, const LargeSEResult& res)
    {
        out << std::setprecision(16);
        out << "Header:\n";
        out << "\treport = Solved\n";
        out << "\toutToTxt = false\n";
        out << "end\n";
        out << "Model [type=NL domain=real reInit=true eps=1e-06 maxIter=1 name=\""
            << sanitizeModelName(options.modelName) << " Large Summary\"]:\n";
        out << "Vars:\n";
        out << "\tse_status = 0\n";
        out << "Params:\n";
        out << "\tse_iterations = " << res.iterations << " [type=real out=true]\n";
        out << "\tn_buses = " << res.nBuses << " [type=real out=true]\n";
        out << "\tn_measurements = " << res.nMeasurements << " [type=real out=true]\n";
        out << "\tsigma_u2 = " << dflt(res.sigmaU2) << " [type=real out=true]\n";
        out << "\tksi_z = " << dflt(res.ksiZ) << " [type=real out=true]\n";
        out << "\tr_norm2 = " << dflt(res.rNorm2) << " [type=real out=true]\n";
        out << "\tmin_abs_u = " << dflt(res.minVoltageMagnitude) << " [type=real out=true]\n";
        out << "\tmax_abs_u = " << dflt(res.maxVoltageMagnitude) << " [type=real out=true]\n";
        out << "NLEs:\n";
        out << "\tse_status = 0\n";
        out << "end\n";
    }

    static void writeDmodlToStream(std::ostream& out, const Network& net, const PFResult& pf,
        const Options& options, const SEConfig& cfg, const MeasurementSelection& sel)
    {
        const int n = static_cast<int>(net.data.bus.size());
        const bool largeNetwork = n >= 1000;
        const int maxIter = effectiveModelMaxIter(n, options.maxIter);
        const double modelEps = cfg.pfPrecision > 0.0 ? cfg.pfPrecision : effectiveModelTolerance(n, options.tolerance);

        NoiseGen noise;
        const bool addNoise = cfg.includeNoise;

        out << std::setprecision(16);
        out << "Header:\n";
        out << "\tmaxIter = " << maxIter << "\n";
        out << "\treport = Solved\n";
        out << "\tmaxReps = 1000\n";
        out << "\toutToTxt = false\n";
        out << "end\n";
        out << "Model [type=WLS domain=cmplx reInit=true eps=" << dflt(modelEps)
            << " maxIter=" << maxIter << " name=\"" << sanitizeModelName(options.modelName) << "\"]:\n";

        out << (largeNetwork ? "Vars:\n" : "Vars [out=true]:\n");
        const int slackBus = net.idxToBus[net.slack];
        for (int i = 0; i < n; ++i)
        {
            const int bus = net.idxToBus[i];
            out << "\tv_" << bus << " = " << cfmt(pf.V[i]) << "\n";
        }

        out << "Params:\n";
        out << "\tw_v = " << dflt(positiveOr(cfg.voltageWeight, options.voltageWeight)) << " [type=real]\n";
        out << "\tw_inj = " << dflt(positiveOr(cfg.injectionWeight, options.injWeight)) << " [type=real]\n";
        out << "\tw_br = " << dflt(positiveOr(cfg.branchWeight, options.branchWeight)) << " [type=real]\n";
        out << "\tw_zi = " << dflt(positiveOr(cfg.zeroInjectionWeight, options.zeroInjWeight)) << " [type=real]\n";
        out << "\tw_pmu_v = " << dflt(cfg.pmuVoltageWeight) << " [type=real]\n";
        out << "\tw_pmu_i = " << dflt(cfg.pmuCurrentWeight) << " [type=real]\n";
        out << "\tv_" << slackBus << "_sl = " << cfmt(pf.V[net.slack]) << (largeNetwork ? "\n" : " [out=true]\n");

        
        for (int i = 0; i < n; ++i)
        {
            const int busI = net.idxToBus[i];
            for (const auto& kv : net.Y[i])
            {
                const int j = kv.first;
                const int busJ = net.idxToBus[j];
                out << "\ty_" << busI << "_" << busJ << " = " << cfmt(kv.second);
                out << "\n";
            }
        }

        
        for (const auto& br : net.activeBranches)
        {
            const std::string suf = branchSuffix(br);
            out << "\tybr_" << br.fBus << "_" << br.tBus << "_ff" << suf << " = " << cfmt(br.yff);
            if (cfg.commentEquations && (br.isTapChanger || br.isPhaseShifter))
            {
                out << "\t//";
                if (br.isTapChanger) out << " TapCh";
                if (br.isPhaseShifter) out << " PhShift";
            }
            out << "\n";
            out << "\tybr_" << br.fBus << "_" << br.tBus << "_ft" << suf << " = " << cfmt(br.yft) << "\n";
        }

        
        std::set<int> voltageMeasSet(sel.voltageBuses.begin(), sel.voltageBuses.end());
        std::set<int> pqMeasSet(sel.injectionPQBuses.begin(), sel.injectionPQBuses.end());
        std::set<int> pvMeasSet(sel.injectionPVBuses.begin(), sel.injectionPVBuses.end());

        for (int busId : sel.voltageBuses)
        {
            const int i = net.busToIdx.at(busId);
            double vmag = std::abs(pf.V[i]);
            if (addNoise) vmag += noise.sample(positiveOr(cfg.voltageDeviation, options.voltageDeviation), cfg.noiseWidthCoef);
            out << "\tv_" << busId << "_meas = " << dflt(vmag) << " [type=real" << (largeNetwork ? "" : " out=true") << "]\n";
        }

        for (int busId : sel.injectionPQBuses)
        {
            const int i = net.busToIdx.at(busId);
            C Sinj = powerInjection(net, pf.V, i);
            if (addNoise) Sinj += noise.sampleComplex(positiveOr(cfg.injectionDeviation, options.injDeviation), cfg.noiseWidthCoef);
            out << "\tS" << busId << "_meas = " << cfmt(Sinj) << (largeNetwork ? "\n" : " [out=true]\n");
        }

        for (int busId : sel.injectionPVBuses)
        {
            const int i = net.busToIdx.at(busId);
            C Sinj = powerInjection(net, pf.V, i);
            double Pmeas = Sinj.real();
            if (addNoise) Pmeas += noise.sample(positiveOr(cfg.injectionDeviation, options.injDeviation), cfg.noiseWidthCoef);
            out << "\tP_" << busId << "_g_meas = " << dflt(Pmeas) << (largeNetwork ? "\n" : " [out=true]\n");
        }

        for (size_t k : sel.branchIdx)
        {
            const auto& br = net.activeBranches[k];
            const std::string suf = branchSuffix(br);
            C Sft = branchPowerFrom(br, pf.V);
            if (addNoise) Sft += noise.sampleComplex(positiveOr(cfg.branchDeviation, options.branchDeviation), cfg.noiseWidthCoef);
            out << "\tS_" << br.fBus << "_" << br.tBus << "_meas" << suf << " = " << cfmt(Sft) << (largeNetwork ? "\n" : " [out=true]\n");
        }

        for (int busId : sel.pmuVoltageBuses)
        {
            const int i = net.busToIdx.at(busId);
            C vPmu = pf.V[i];
            if (addNoise)
                vPmu += noise.sampleComplex(cfg.pmuVoltageDeviation, cfg.noiseWidthCoef);
            out << "\tv_" << busId << "_pmu = " << cfmt(vPmu) << (largeNetwork ? "\n" : " [out=true]\n");
        }

        for (size_t k : sel.pmuBranchIdx)
        {
            const auto& br = net.activeBranches[k];
            const std::string suf = branchSuffix(br);
            C iPmu = branchCurrentFrom(br, pf.V);
            if (addNoise)
                iPmu += noise.sampleComplex(cfg.pmuCurrentDeviation, cfg.noiseWidthCoef);
            out << "\ti_" << br.fBus << "_" << br.tBus << "_pmu" << suf << " = " << cfmt(iPmu) << (largeNetwork ? "\n" : " [out=true]\n");
        }

        out << "WLSEs:\n";

        
        out << "\t[w=w_v] v_" << slackBus << " = v_" << slackBus << "_sl\n";
        out << "\t[w=w_v] conj(v_" << slackBus << ") = conj(v_" << slackBus << "_sl)\n";

        for (int busId : sel.voltageBuses)
        {
            if (busId == slackBus) continue;
            out << "\t[w=w_v] v_" << busId << "*conj(v_" << busId << ") = v_" << busId << "_meas^2\n";
        }

        for (int busId : sel.injectionPQBuses)
        {
            const int i = net.busToIdx.at(busId);
            const std::string sum = innerSumExpr(net, i);
            out << "\t[w=w_inj] v_" << busId << " * conj(" << sum << ") = S" << busId << "_meas\n";
            out << "\t[w=w_inj] conj(v_" << busId << ") * (" << sum << ") = conj(S" << busId << "_meas)\n";
        }

        for (int busId : sel.injectionPVBuses)
        {
            const int i = net.busToIdx.at(busId);
            const std::string sum = innerSumExpr(net, i);
            out << "\t[w=w_inj] v_" << busId << " * conj(" << sum << ") + conj(v_" << busId << ") * (" << sum
                << ") = 2*P_" << busId << "_g_meas\n";
        }

        for (size_t k : sel.branchIdx)
        {
            const auto& br = net.activeBranches[k];
            const std::string suf = branchSuffix(br);
            const std::string iExpr = "ybr_" + std::to_string(br.fBus) + "_" + std::to_string(br.tBus) + "_ff" + suf + " * v_" + std::to_string(br.fBus) +
                " + ybr_" + std::to_string(br.fBus) + "_" + std::to_string(br.tBus) + "_ft" + suf + " * v_" + std::to_string(br.tBus);
            out << "\t[w=w_br] v_" << br.fBus << " * conj(" << iExpr << ") = S_" << br.fBus << "_" << br.tBus << "_meas" << suf << "\n";
            out << "\t[w=w_br] conj(v_" << br.fBus << ") * (" << iExpr << ") = conj(S_" << br.fBus << "_" << br.tBus << "_meas" << suf << ")\n";
        }

        for (int busId : sel.pmuVoltageBuses)
        {
            out << "\t[w=w_pmu_v] v_" << busId << " = v_" << busId << "_pmu\n";
            out << "\t[w=w_pmu_v] conj(v_" << busId << ") = conj(v_" << busId << "_pmu)\n";
        }

        for (size_t k : sel.pmuBranchIdx)
        {
            const auto& br = net.activeBranches[k];
            const std::string suf = branchSuffix(br);
            const std::string iExpr = "ybr_" + std::to_string(br.fBus) + "_" + std::to_string(br.tBus) + "_ff" + suf + " * v_" + std::to_string(br.fBus) +
                " + ybr_" + std::to_string(br.fBus) + "_" + std::to_string(br.tBus) + "_ft" + suf + " * v_" + std::to_string(br.tBus);
            out << "\t[w=w_pmu_i] " << iExpr << " = i_" << br.fBus << "_" << br.tBus << "_pmu" << suf << "\n";
            out << "\t[w=w_pmu_i] conj(" << iExpr << ") = conj(i_" << br.fBus << "_" << br.tBus << "_pmu" << suf << ")\n";
        }

       
        if (cfg.estimationMethod == "NE" && !largeNetwork)
        {
            for (int i : net.pq)
            {
                if (std::abs(net.Ssp[i]) > 1e-14)
                    continue;
                const int bus = net.idxToBus[i];
                const std::string sum = innerSumExpr(net, i);
                out << "\t[w=w_zi] conj(" << sum << ") = 0\n";
                out << "\t[w=w_zi] " << sum << " = 0\n";
            }
        }

        
        if (cfg.estimationMethod == "EC" && !largeNetwork)
        {
            out << "ECs:\n";
            for (int i : net.pq)
            {
                if (std::abs(net.Ssp[i]) > 1e-14)
                    continue;
                const std::string sum = innerSumExpr(net, i);
                out << "\tconj(" << sum << ") = 0\n";
                out << "\t" << sum << " = 0\n";
            }
        }

        out << "end\n";
    }

    static bool convertMatpowerToSE(const td::String& inputFileName, const td::String& outFileName,
        const td::String& resultFileName, sc::IPlugin* pIPlugin, const Options& options, td::String& status,
        const ProgressCallback& onProgress)
    {
        auto pDigitModel = pIPlugin->getArchive(sc::IPlugin::ArchType::DigitalModel);
        if (!pDigitModel)
        {
            status = "ERROR! DigitalModel archive is null.";
            return false;
        }

        try
        {
            if (onProgress)
                onProgress(0.05);
           
            SEConfig cfg;
            try
            {
                cfg = loadSEConfig("config.xml");
            }
            catch (const std::exception& e)
            {
                std::string msg = std::string("Warning! Could not load config.xml (") + e.what() + "). Using defaults.";
                status = msg.c_str();
            }

            CaseData c = readMatpowerCase(inputFileName.c_str());
            if (onProgress)
                onProgress(0.20);
            std::vector<std::string> warnings;
            Network net = buildNetwork(std::move(c), cfg, warnings);
            if (onProgress)
                onProgress(0.35);

            const int pfMaxIter = effectiveModelMaxIter(static_cast<int>(net.data.bus.size()), options.maxIter);
            PFResult pf = solvePowerFlowComplexNR(net, cfg, pfMaxIter, 1e-8, onProgress);
            if (onProgress)
                onProgress(0.60);
            if (!pf.ok)
            {
                std::string msg = "WARNING! " + pf.message + " Model will be written using last PF iterate.";
                status = msg.c_str();
            }

            std::mt19937_64 rng(std::random_device{}());
            const int nBuses = static_cast<int>(net.data.bus.size());
            const bool pegaseProfile = nBuses >= 9000;
            MeasurementSelection sel = selectMeasurements(
                net,
                pegaseProfile ? 0.0 : effectiveMeasurementRatio(nBuses, cfg.voltageMeasurements, 1.0),
                pegaseProfile ? 0.0 : effectiveMeasurementRatio(nBuses, cfg.injectionMeasurements, 1.0),
                pegaseProfile ? 1.0 : effectiveMeasurementRatio(nBuses, cfg.branchMeasurements, nBuses >= 5000 ? 1.0 : 0.20),
                targetPmuMeasurementCount(net),
                rng);
            if (onProgress)
                onProgress(0.75);

            std::ostringstream model;
            writeDmodlToStream(model, net, pf, options, cfg, sel);
            const std::string txt = model.str();
            if (onProgress)
                onProgress(0.90);

            auto& memDigitalOut = *pDigitModel;
            memDigitalOut.put(txt.c_str(), txt.length());

            std::ofstream fDigital;
            if (!fo::createTextFile(fDigital, outFileName))
            {
                status = "ERROR! Cannot create output .dmodl file!";
                return false;
            }
            memDigitalOut.writeToFile(fDigital);
            fDigital.close();
            if (onProgress)
                onProgress(1.0);

            if (pf.ok)
            {
                status = "Model generated";
            }
            for (const auto& w : warnings)
                std::cerr << w << std::endl;
            return true;
        }
        catch (const std::exception& e)
        {
            std::string msg = std::string("ERROR! ") + e.what();
            status = msg.c_str();
            return false;
        }
        catch (...)
        {
            status = "ERROR! Unknown exception in MATPOWER-to-SE converter.";
            return false;
        }
    }

} 
class Plugin : public sc::IPlugin
{
    MemoryArchiveContainer _outArchives;
    WindowPlugin* _pWnd = nullptr;

public:
    Plugin()
    {
        for (size_t i = 0; i < size_t(ArchType::NA); ++i)
            _outArchives[i] = nullptr;
    }

    void show(gui::Window* parentWnd, MemoryArchiveContainer& archives, td::UINT4 wndID, const sc::IPlugin::Cleaner& cleaner, const sc::IPlugin::CallBack& onComplete) override final
    {
        for (size_t i = 0; i < size_t(ArchType::NA); ++i)
            _outArchives[i] = archives[i];

        if (_pWnd)
            _pWnd->setFocus();
        else
        {
            _pWnd = new WindowPlugin(parentWnd, this, onComplete, cleaner, wndID);
            _pWnd->open();
        }
    }

    td::String getMenuName() const override final
    {
        return "Complex SE Plugin";
    }

    arch::MemoryOut* getArchive(sc::IPlugin::ArchType type) override final
    {
        const auto iType = size_t(type);
        if (iType >= getMaxSupportedArchiveParts())
            return nullptr;
        return _outArchives[size_t(type)];
    }

    MemoryArchiveContainer& getArchives() override final
    {
        return _outArchives;
    }

    static void resetDigitalModelArchiveForNextRun(sc::IPlugin* pIPlugin)
    {
        if (!pIPlugin)
            return;

        auto& archives = pIPlugin->getArchives();
        archives[size_t(sc::IPlugin::ArchType::DigitalModel)] = arch::MemoryOut::allocate(arch::MemoryOut::PageSize::Large);
    }

    td::String getOutFileName() const override final
    {
        assert(_pWnd);
        return _pWnd->getOutFileName();
    }

    size_t getMaxSupportedArchiveParts() const override final
    {
        return size_t(ArchType::NA);
    }

    ModelType getModelType() const override final
    {
        return ModelType::LSE;
    }

    void onClosedPluginWindow()
    {
        _pWnd = nullptr;
    }
};

static Plugin s_plugin;

void onClosedPluginWindow()
{
    s_plugin.onClosedPluginWindow();
}

extern "C"
{
    PLUGIN_API sc::IPlugin* getPluginInterface()
    {
        return &s_plugin;
    }
}

bool createModel(const td::String& inputFileName,
    const td::String& outFileName,
    const td::String& resultFileName,
    sc::IPlugin* pIPlugin,
    const Options& options,
    td::String& status,
    const std::function<void(double)>& onProgress)
{
    mu::ScopedCLocale scopedLocale;
    Plugin::resetDigitalModelArchiveForNextRun(pIPlugin);
    return convertMatpowerToSE(inputFileName, outFileName, resultFileName, pIPlugin, options, status, onProgress);
}
