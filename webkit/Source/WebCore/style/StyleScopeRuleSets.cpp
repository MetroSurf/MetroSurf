/*
 * Copyright (C) 1999 Lars Knoll (knoll@kde.org)
 *           (C) 2004-2005 Allan Sandfeld Jensen (kde@carewolf.com)
 * Copyright (C) 2006, 2007 Nicholas Shanks (webkit@nickshanks.com)
 * Copyright (C) 2005, 2006, 2007, 2008, 2009, 2010, 2011, 2012 Apple Inc. All rights reserved.
 * Copyright (C) 2007 Alexey Proskuryakov <ap@webkit.org>
 * Copyright (C) 2007, 2008 Eric Seidel <eric@webkit.org>
 * Copyright (C) 2008, 2009 Torch Mobile Inc. All rights reserved. (http://www.torchmobile.com/)
 * Copyright (c) 2011, Code Aurora Forum. All rights reserved.
 * Copyright (C) Research In Motion Limited 2011. All rights reserved.
 * Copyright (C) 2013 Google Inc. All rights reserved.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * along with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "config.h"
#include "StyleScopeRuleSets.h"

#include "CSSPropertyParser.h"
#include "CSSSelectorParser.h"
#include "CSSStyleSheet.h"
#include "CSSViewTransitionRule.h"
#include "DeclarationOrigin.h"
#include "DocumentInlines.h"
#include "DocumentPage.h"
#include "ExtensionStyleSheets.h"
#include "FrameLoader.h"
#include "HTMLNames.h"
#include "LocalFrame.h"
#include "LocalFrameLoaderClient.h"
#include "MediaQueryEvaluator.h"
#include "Page.h"
#include "RuleSetBuilder.h"
#include "StyleDocumentScope.h"
#include "StyleInvalidator.h"
#include "StyleResolver.h"
#include "StyleSheetContents.h"
#include <JavaScriptCore/ConsoleTypes.h>
#include <ranges>
#include <wtf/MainThread.h>
#include <wtf/PointerComparison.h>

namespace WebCore {
namespace Style {

ScopeRuleSets::ScopeRuleSets(Resolver& styleResolver)
    : m_authorStyle(RuleSet::create())
    , m_styleResolver(styleResolver)
{
}

ScopeRuleSets::~ScopeRuleSets()
{
    RELEASE_ASSERT(!m_isInvalidatingStyleWithRuleSets);
}

RuleSet* ScopeRuleSets::userAgentMediaQueryStyle() const
{
    updateUserAgentMediaQueryStyleIfNeeded();
    return m_userAgentMediaQueryStyle.get();
}

void ScopeRuleSets::updateUserAgentMediaQueryStyleIfNeeded() const
{
    if (!UserAgentStyle::mediaQueryStyleSheet)
        return;

    auto ruleCount = UserAgentStyle::mediaQueryStyleSheet->ruleCount();
    if (m_userAgentMediaQueryStyle && ruleCount == m_userAgentMediaQueryRuleCountOnUpdate)
        return;
    m_userAgentMediaQueryRuleCountOnUpdate = ruleCount;

    // Media queries on user agent sheet need to evaluated in document context. They behave like author sheets in this respect.
    auto& mediaQueryEvaluator = m_styleResolver.mediaQueryEvaluator();

    m_userAgentMediaQueryStyle = RuleSet::create();

    RuleSetBuilder builder(*m_userAgentMediaQueryStyle, mediaQueryEvaluator, &m_styleResolver);
    SUPPRESS_UNCOUNTED_ARG builder.addRulesFromSheet(*UserAgentStyle::mediaQueryStyleSheet);
}

RuleSet* ScopeRuleSets::dynamicViewTransitionsStyle() const
{
    return m_dynamicViewTransitionsStyle.get();
}

RuleSet* ScopeRuleSets::userStyle() const
{
    if (m_usesSharedUserStyle)
        return m_styleResolver.document().styleScope().resolver().ruleSets().userStyle();
    return m_userStyle.get();
}

RuleSet* ScopeRuleSets::styleForDeclarationOrigin(DeclarationOrigin origin)
{
    switch (origin) {
    case DeclarationOrigin::Author:
        return m_authorStyle.get();

    case DeclarationOrigin::User:
        return userStyle();

    case DeclarationOrigin::UserAgent:
        return userAgentMediaQueryStyle();
    }

    ASSERT_NOT_REACHED();
    return nullptr;
}

void ScopeRuleSets::initializeUserStyle()
{
    CheckedRef extensionStyleSheets = protect(m_styleResolver.document())->extensionStyleSheets();
    auto& mediaQueryEvaluator = m_styleResolver.mediaQueryEvaluator();

    auto userStyle = RuleSet::create();

    if (RefPtr pageUserSheet = extensionStyleSheets->pageUserSheet()) {
        RuleSetBuilder builder(userStyle, mediaQueryEvaluator, &m_styleResolver);
        builder.addRulesFromSheet(protect(pageUserSheet->contents()));
    }

#if ENABLE(APP_BOUND_DOMAINS)
    RefPtr page = m_styleResolver.document().page();
    RefPtr localMainFrame = page ? dynamicDowncast<LocalFrame>(page->mainFrame()) : nullptr;
    if (!extensionStyleSheets->injectedUserStyleSheets().isEmpty() && page && localMainFrame && localMainFrame->loader().client().shouldEnableInAppBrowserPrivacyProtections())
        protect(m_styleResolver.document())->addConsoleMessage(MessageSource::Security, MessageLevel::Warning, "Ignoring user style sheet for non-app bound domain."_s);
    else {
        collectRulesFromUserStyleSheets(extensionStyleSheets->injectedUserStyleSheets(), userStyle, mediaQueryEvaluator);
        if (page && localMainFrame && !extensionStyleSheets->injectedUserStyleSheets().isEmpty())
            localMainFrame->loader().client().notifyPageOfAppBoundBehavior();
    }
#else
    collectRulesFromUserStyleSheets(extensionStyleSheets->injectedUserStyleSheets(), userStyle, mediaQueryEvaluator);
#endif
    collectRulesFromUserStyleSheets(extensionStyleSheets->documentUserStyleSheets(), userStyle, mediaQueryEvaluator);

    if (userStyle->ruleCount() > 0 || userStyle->pageRules().size() > 0)
        m_userStyle = WTF::move(userStyle);
}

void ScopeRuleSets::collectRulesFromUserStyleSheets(const Vector<Ref<CSSStyleSheet>>& userSheets, RuleSet& userStyle, const MQ::MediaQueryEvaluator& mediaQueryEvaluator)
{
    RuleSetBuilder builder(userStyle, mediaQueryEvaluator, &m_styleResolver);
    for (auto& sheet : userSheets) {
        ASSERT(sheet->contents().isUserStyleSheet());
        builder.addRulesFromSheet(protect(sheet->contents()));
    }
}

void ScopeRuleSets::resetAuthorStyle()
{
    m_isAuthorStyleDefined = true;
    m_authorStyle = RuleSet::create();
#if defined(METROSURF)
    m_authorSheets.clear();
    m_removedAuthorRuleCount = 0;
    m_hasCollectedFeatures = false;
#endif
}

void ScopeRuleSets::resetUserAgentMediaQueryStyle()
{
    m_userAgentMediaQueryStyle = nullptr;
}

bool ScopeRuleSets::hasViewportDependentMediaQueries() const
{
    if (m_authorStyle->hasViewportDependentMediaQueries())
        return true;
    if (m_userStyle && m_userStyle->hasViewportDependentMediaQueries())
        return true;
    if (m_userAgentMediaQueryStyle && m_userAgentMediaQueryStyle->hasViewportDependentMediaQueries())
        return true;

    return false;
}

bool ScopeRuleSets::hasContainerQueries() const
{
    if (m_authorStyle->hasContainerQueries())
        return true;
    if (m_userStyle && m_userStyle->hasContainerQueries())
        return true;
    if (m_userAgentMediaQueryStyle && m_userAgentMediaQueryStyle->hasContainerQueries())
        return true;

    return false;
}

bool ScopeRuleSets::hasScopeRules() const
{
    if (m_authorStyle->hasScopeRules())
        return true;
    if (m_userStyle && m_userStyle->hasScopeRules())
        return true;
    if (m_userAgentMediaQueryStyle && m_userAgentMediaQueryStyle->hasScopeRules())
        return true;

    return false;
}

RefPtr<StyleRuleViewTransition> ScopeRuleSets::viewTransitionRule() const
{
    if (auto viewTransitionRule = m_authorStyle->viewTransitionRule())
        return viewTransitionRule;
    if (m_userStyle && m_userStyle->viewTransitionRule())
        return m_userStyle->viewTransitionRule();
    if (m_userAgentMediaQueryStyle && m_userAgentMediaQueryStyle->viewTransitionRule())
        return m_userAgentMediaQueryStyle->viewTransitionRule();
    return nullptr;
}

std::optional<DynamicMediaQueryEvaluationChanges> ScopeRuleSets::evaluateDynamicMediaQueryRules(const MQ::MediaQueryEvaluator& evaluator)
{
    std::optional<DynamicMediaQueryEvaluationChanges> evaluationChanges;

    auto evaluate = [&](auto* ruleSet) {
        if (!ruleSet)
            return;
        if (auto changes = ruleSet->evaluateDynamicMediaQueryRules(evaluator)) {
            if (evaluationChanges)
                evaluationChanges->append(WTF::move(*changes));
            else
                evaluationChanges = changes;
        }
    };

    evaluate(&authorStyle());
    evaluate(userStyle());
    evaluate(userAgentMediaQueryStyle());

    return evaluationChanges;
}

void ScopeRuleSets::appendAuthorStyleSheets(std::span<const Ref<CSSStyleSheet>> styleSheets, MQ::MediaQueryEvaluator* mediaQueryEvaluator, InspectorCSSOMWrappers& inspectorCSSOMWrappers)
{
#if defined(METROSURF)
    auto firstNewIndex = m_authorSheets.size();
    RefPtr<CSSStyleSheet> previousSheet;
    for (auto& cssSheet : styleSheets) {
        bool isDuplicate = previousSheet && &previousSheet->contents() == &cssSheet->contents() && previousSheet->mediaQueries().isEmpty() && cssSheet->mediaQueries().isEmpty();
        m_authorSheets.append({ cssSheet, cssSheet->contents(), 0, 0, isDuplicate });
        inspectorCSSOMWrappers.collectFromStyleSheetIfNeeded(cssSheet);
        if (!isDuplicate)
            previousSheet = cssSheet.ptr();
    }
    Vector<AuthorSheet*> newSheets;
    for (auto& sheet : m_authorSheets.mutableSpan().subspan(firstNewIndex))
        newSheets.append(&sheet);
    addRulesOfAuthorSheets(newSheets, *mediaQueryEvaluator);
    updateAuthorSheetOrders();
#else
    RuleSetBuilder builder(*m_authorStyle, *mediaQueryEvaluator, &m_styleResolver, RuleSetBuilder::ShrinkToFit::Enable);

    RefPtr<CSSStyleSheet> previous;
    for (auto& cssSheet : styleSheets) {
        ASSERT(!cssSheet->disabled());
        // In some cases, we have many identical <style> tags. To avoid pathological behavior, we check the one-previous <style> and skip adding a new one when
        // the content is exact same to the previous one.
        if (previous) {
            if (&previous->contents() == &cssSheet->contents() && previous->mediaQueries().isEmpty() && cssSheet->mediaQueries().isEmpty()) {
                inspectorCSSOMWrappers.collectFromStyleSheetIfNeeded(cssSheet);
                continue;
            }
        }

        builder.addRulesFromSheet(protect(cssSheet->contents()), cssSheet->mediaQueries());
        inspectorCSSOMWrappers.collectFromStyleSheetIfNeeded(cssSheet);
        previous = cssSheet.ptr();
    }

    collectFeatures();
#endif
}

#if defined(METROSURF)
void ScopeRuleSets::addRulesOfAuthorSheets(const Vector<AuthorSheet*>& sheets, const MQ::MediaQueryEvaluator& mediaQueryEvaluator)
{
    RELEASE_ASSERT(!m_isInvalidatingStyleWithRuleSets);
    bool addsFeatures = m_hasCollectedFeatures && m_defaultStyleVersionOnFeatureCollection == UserAgentStyle::defaultStyleVersion
        && m_userAgentMediaQueryStyleOnFeatureCollection == userAgentMediaQueryStyle() && m_userStyleOnFeatureCollection == userStyle();
    RuleFeatureSet features;
    if (addsFeatures)
        features = m_authorStyle->takeFeatures();
    {
        auto shrinkToFit = m_authorStyle->ruleCount() ? RuleSetBuilder::ShrinkToFit::Disable : RuleSetBuilder::ShrinkToFit::Enable;
        RuleSetBuilder builder(*m_authorStyle, mediaQueryEvaluator, &m_styleResolver, shrinkToFit);
        for (auto* sheet : sheets) {
            sheet->firstPosition = m_authorStyle->ruleCount();
            if (!sheet->isDuplicate)
                builder.addRulesFromSheet(sheet->contents, sheet->sheet->mediaQueries());
            sheet->endPosition = m_authorStyle->ruleCount();
        }
    }
    if (!addsFeatures) {
        collectFeatures();
        return;
    }

    auto newFeatures = m_authorStyle->takeFeatures();
    features.add(newFeatures);
    m_authorStyle->setFeatures(WTF::move(features));
    m_features.add(newFeatures);

    auto removeKeys = [](auto& ruleSets, auto& changedFeatures) {
        if (ruleSets.isEmpty())
            return;
        for (auto& key : changedFeatures.keys())
            ruleSets.remove(key);
    };
    removeKeys(m_idInvalidationRuleSets, newFeatures.idRules);
    removeKeys(m_classInvalidationRuleSets, newFeatures.classRules);
    removeKeys(m_attributeInvalidationRuleSets, newFeatures.attributeRules);
    removeKeys(m_pseudoClassInvalidationRuleSets, newFeatures.pseudoClassRules);
    removeKeys(m_hasPseudoClassInvalidationRuleSets, newFeatures.hasPseudoClassRules);
    m_customPropertyNamesInStyleContainerQueries = std::nullopt;
    m_cachedSelectorsForStyleAttribute = std::nullopt;
}

void ScopeRuleSets::updateAuthorSheetOrders()
{
    Vector<RuleSet::SheetOrder> orders;
    unsigned order = 0;
    for (auto& sheet : m_authorSheets) {
        if (sheet.firstPosition < sheet.endPosition)
            orders.append({ sheet.firstPosition, ++order });
    }
    if (std::ranges::is_sorted(orders, { }, &RuleSet::SheetOrder::firstPosition))
        orders.clear();
    else
        std::ranges::sort(orders, { }, &RuleSet::SheetOrder::firstPosition);
    m_authorStyle->setSheetOrders(WTF::move(orders));
}

static bool hasOnlyRulesOfItsOwn(const Vector<Ref<StyleRuleBase>>& rules)
{
    return std::ranges::all_of(rules, [](auto& rule) {
        switch (rule->type()) {
        case StyleRuleType::Style:
        case StyleRuleType::NestedDeclarations:
        case StyleRuleType::Keyframes:
        case StyleRuleType::Charset:
        case StyleRuleType::Namespace:
            return true;
        case StyleRuleType::StyleWithNesting:
            return hasOnlyRulesOfItsOwn(downcast<StyleRuleWithNesting>(rule.get()).nestedRules());
        case StyleRuleType::Media:
        case StyleRuleType::Supports:
        case StyleRuleType::Container:
        case StyleRuleType::StartingStyle:
        case StyleRuleType::Scope:
            return hasOnlyRulesOfItsOwn(downcast<StyleRuleGroup>(rule.get()).childRules());
        default:
            return false;
        }
    });
}

static bool hasOnlyRulesOfItsOwn(const StyleSheetContents& contents)
{
    return contents.importRules().isEmpty() && contents.layerRulesBeforeImportRules().isEmpty() && hasOnlyRulesOfItsOwn(contents.childRules());
}

static void forEachKeyframesName(const Vector<Ref<StyleRuleBase>>& rules, NOESCAPE const Function<void(const AtomString&)>& function)
{
    for (auto& rule : rules) {
        if (auto* keyframes = dynamicDowncast<StyleRuleKeyframes>(rule.get()))
            function(keyframes->name());
        else if (auto* group = dynamicDowncast<StyleRuleGroup>(rule.get()))
            forEachKeyframesName(group->childRules(), function);
    }
}

static void forEachKeyframes(const Vector<Ref<StyleRuleBase>>& rules, NOESCAPE const Function<void(const StyleRuleKeyframes&)>& function)
{
    for (auto& rule : rules) {
        if (auto* keyframes = dynamicDowncast<StyleRuleKeyframes>(rule.get()))
            function(*keyframes);
        else if (auto* group = dynamicDowncast<StyleRuleGroup>(rule.get()))
            forEachKeyframes(group->childRules(), function);
    }
}

static String keyframesText(const StyleRuleKeyframes& rule)
{
    StringBuilder builder;
    for (auto& keyframe : rule.keyframes())
        builder.append(keyframe->cssText(), '\n');
    return String { builder.toString() };
}

#define METROSURF_NOT_IN_PLACE(reason) return false

bool ScopeRuleSets::updateAuthorStyleSheetsInPlace(std::span<const Ref<CSSStyleSheet>> activeSheets, const HashSet<const StyleSheetContents*>& changedContents, MQ::MediaQueryEvaluator& mediaQueryEvaluator, InspectorCSSOMWrappers& inspectorCSSOMWrappers)
{
    static constexpr unsigned maximumRuleCount = 500'000;
    if (!m_hasCollectedFeatures || m_authorStyle->ruleCount() > maximumRuleCount)
        METROSURF_NOT_IN_PLACE("features not collected"_s);

    HashMap<const CSSStyleSheet*, size_t> indexBefore;
    for (size_t i = 0; i < m_authorSheets.size(); ++i) {
        if (!indexBefore.add(m_authorSheets[i].sheet.ptr(), i).isNewEntry)
            METROSURF_NOT_IN_PLACE("same sheet twice"_s);
    }

    Vector<bool> isUsed;
    isUsed.fill(false, m_authorSheets.size());
    Vector<AuthorSheet> sheets;
    Vector<bool> isNew;
    for (auto& activeSheet : activeSheets) {
        auto& contents = activeSheet->contents();
        auto it = indexBefore.find(activeSheet.ptr());
        if (it != indexBefore.end() && m_authorSheets[it->value].contents.ptr() == &contents && !changedContents.contains(&contents)) {
            isUsed[it->value] = true;
            sheets.append(m_authorSheets[it->value]);
            isNew.append(false);
        } else {
            sheets.append({ activeSheet, contents });
            isNew.append(true);
        }
    }

    HashSet<const StyleSheetContents*> movedOrAddedContents;
    Vector<AuthorSheet*> sheetsToAdd;
    AuthorSheet* previous = nullptr;
    for (size_t i = 0; i < sheets.size(); ++i) {
        auto& sheet = sheets[i];
        if (isNew[i] || sheet.isDuplicate) {
            bool isUnconditional = sheet.sheet->mediaQueries().isEmpty();
            sheet.isDuplicate = isUnconditional && previous && previous->contents.ptr() == sheet.contents.ptr() && previous->sheet->mediaQueries().isEmpty();
            sheet.firstPosition = sheet.endPosition = 0;
            if (sheet.isDuplicate)
                continue;
            movedOrAddedContents.add(sheet.contents.ptr());
            size_t source = notFound;
            if (isUnconditional && !changedContents.contains(sheet.contents.ptr())) {
                for (size_t j = 0; j < m_authorSheets.size() && source == notFound; ++j) {
                    auto& candidate = m_authorSheets[j];
                    if (!isUsed[j] && !candidate.isDuplicate && candidate.contents.ptr() == sheet.contents.ptr() && candidate.sheet->mediaQueries().isEmpty())
                        source = j;
                }
            }
            if (source != notFound) {
                if (Invalidator::phoneHasLayers(sheet.contents))
                    METROSURF_NOT_IN_PLACE("moved with layers"_s);
                isUsed[source] = true;
                sheet.firstPosition = m_authorSheets[source].firstPosition;
                sheet.endPosition = m_authorSheets[source].endPosition;
            } else
                sheetsToAdd.append(&sheet);
        }
        previous = &sheet;
    }

    Vector<RuleSet::PositionRange> removedRanges;
    unsigned removedRuleCount = m_removedAuthorRuleCount;
    for (size_t i = 0; i < m_authorSheets.size(); ++i) {
        auto& sheet = m_authorSheets[i];
        if (isUsed[i] || sheet.isDuplicate)
            continue;
        if (!hasOnlyRulesOfItsOwn(sheet.contents))
            METROSURF_NOT_IN_PLACE("removed has other rules"_s);
        if (sheet.firstPosition < sheet.endPosition)
            removedRanges.append({ sheet.firstPosition, sheet.endPosition });
        removedRuleCount += sheet.endPosition - sheet.firstPosition;
    }
    if (removedRuleCount > std::max(4000u, m_authorStyle->ruleCount() / 2))
        METROSURF_NOT_IN_PLACE("many removed"_s);
    for (auto* sheet : sheetsToAdd) {
        if (!hasOnlyRulesOfItsOwn(sheet->contents))
            METROSURF_NOT_IN_PLACE("added has other rules"_s);
    }

    HashSet<AtomString> keyframesInOrder;
    if (!movedOrAddedContents.isEmpty()) {
        HashMap<AtomString, const StyleSheetContents*> keyframes;
        HashSet<const StyleSheetContents*> visited;
        for (auto& sheet : sheets) {
            auto* contents = sheet.contents.ptr();
            if (!visited.add(contents).isNewEntry)
                continue;
            forEachKeyframesName(contents->childRules(), [&](auto& name) {
                auto* other = keyframes.add(name, contents).iterator->value;
                if (other != contents && (movedOrAddedContents.contains(other) || movedOrAddedContents.contains(contents)))
                    keyframesInOrder.add(name);
            });
        }
    }
    if (!keyframesInOrder.isEmpty()) {
        HashMap<AtomString, String> texts;
        HashSet<AtomString> different;
        HashSet<const StyleSheetContents*> visited;
        for (auto& sheet : sheets) {
            if (!visited.add(sheet.contents.ptr()).isNewEntry)
                continue;
            forEachKeyframes(sheet.contents->childRules(), [&](auto& rule) {
                if (!keyframesInOrder.contains(rule.name()) || different.contains(rule.name()))
                    return;
                auto text = keyframesText(rule);
                if (auto result = texts.add(rule.name(), text); !result.isNewEntry && result.iterator->value != text)
                    different.add(rule.name());
            });
        }
        keyframesInOrder = WTF::move(different);
    }
    HashMap<AtomString, Ref<StyleRuleKeyframes>> lastKeyframes;
    if (!keyframesInOrder.isEmpty()) {
        for (auto& sheet : sheets) {
            unsigned count = 0;
            forEachKeyframesName(sheet.contents->childRules(), [&](auto& name) {
                count += keyframesInOrder.contains(name);
            });
            if (count && !sheet.sheet->mediaQueries().isEmpty())
                METROSURF_NOT_IN_PLACE("keyframes with a condition"_s);
            for (auto& rule : sheet.contents->childRules()) {
                RefPtr keyframes = dynamicDowncast<StyleRuleKeyframes>(rule.get());
                if (!keyframes || !keyframesInOrder.contains(keyframes->name()))
                    continue;
                --count;
                auto name = keyframes->name();
                lastKeyframes.set(name, keyframes.releaseNonNull());
            }
            if (count)
                METROSURF_NOT_IN_PLACE("keyframes with a condition"_s);
        }
    }

    std::ranges::sort(removedRanges, { }, &RuleSet::PositionRange::first);
    m_authorStyle->removeRules(removedRanges);
    m_removedAuthorRuleCount = removedRuleCount;
    for (size_t i = 0; i < sheets.size(); ++i) {
        if (isNew[i])
            inspectorCSSOMWrappers.collectFromStyleSheetIfNeeded(sheets[i].sheet);
    }
    if (!sheetsToAdd.isEmpty())
        addRulesOfAuthorSheets(sheetsToAdd, mediaQueryEvaluator);
    for (auto& keyframes : lastKeyframes.values())
        Ref { m_styleResolver }->addKeyframeStyle(keyframes.copyRef());
    m_authorSheets = WTF::move(sheets);
    updateAuthorSheetOrders();
    return true;
}
#endif

void ScopeRuleSets::collectFeatures() const
{
    RELEASE_ASSERT(isMainThread());
    RELEASE_ASSERT(!m_isInvalidatingStyleWithRuleSets);

    m_features.clear();
    if (UserAgentStyle::defaultStyle)
        m_features.add(UserAgentStyle::defaultStyle->features());
    m_defaultStyleVersionOnFeatureCollection = UserAgentStyle::defaultStyleVersion;

    if (RefPtr userAgentMediaQueryStyle = this->userAgentMediaQueryStyle())
        m_features.add(userAgentMediaQueryStyle->features());

    if (m_authorStyle)
        m_features.add(m_authorStyle->features());
    if (RefPtr userStyle = this->userStyle())
        m_features.add(userStyle->features());

    m_idInvalidationRuleSets.clear();
    m_classInvalidationRuleSets.clear();
    m_attributeInvalidationRuleSets.clear();
    m_pseudoClassInvalidationRuleSets.clear();
    m_hasPseudoClassInvalidationRuleSets.clear();

    m_customPropertyNamesInStyleContainerQueries = std::nullopt;

    m_cachedSelectorsForStyleAttribute = std::nullopt;

#if defined(METROSURF)
    m_hasCollectedFeatures = true;
    m_userAgentMediaQueryStyleOnFeatureCollection = this->userAgentMediaQueryStyle();
    m_userStyleOnFeatureCollection = this->userStyle();
#else
    m_features.shrinkToFit();
#endif
}

// Classifies a :has() argument for sibling-combinator invalidation. Recurses into logical
// :is()/:where()/:not()/:has(); other pseudo-classes are leaf "non-logical" pseudos.
struct HasArgumentSiblingInfo {
    bool hasSiblingCombinator { false }; // + or ~
    bool hasPositionalPseudo { false }; // :nth-child(), :first-child, ... (sibling-relative)
    bool hasNonLogicalPseudo { false }; // any non-logical pseudo-class (positional, stateful, etc.)

    OptionSet<HasArgumentProperty> properties() const
    {
        OptionSet<HasArgumentProperty> result;
        if (hasSiblingCombinator || hasPositionalPseudo)
            result.add(HasArgumentProperty::OrderSensitive);
        if (hasSiblingCombinator && !hasNonLogicalPseudo)
            result.add(HasArgumentProperty::StructuralSibling);
        return result;
    }
};

static void scanHasArgument(const CSSSelector& complexSelector, HasArgumentSiblingInfo& info)
{
    for (const CSSSelector* simpleSelector = &complexSelector; simpleSelector; simpleSelector = simpleSelector->precedingInComplexSelector()) {
        auto relation = simpleSelector->relation();
        if (relation == CSSSelector::Relation::DirectAdjacent || relation == CSSSelector::Relation::IndirectAdjacent)
            info.hasSiblingCombinator = true;
        if (simpleSelector->match() == CSSSelector::Match::PseudoClass && !isLogicalCombinationPseudoClass(simpleSelector->pseudoClass())) {
            info.hasNonLogicalPseudo = true;
            if (pseudoClassIsRelativeToSiblings(simpleSelector->pseudoClass()))
                info.hasPositionalPseudo = true;
        }
        if (const CSSSelectorList* selectorList = simpleSelector->selectorList()) {
            for (const auto& subSelector : *selectorList)
                scanHasArgument(subSelector, info);
        }
    }
}

static OptionSet<HasArgumentProperty> hasArgumentProperties(const CSSSelectorList& argument)
{
    HasArgumentSiblingInfo info;
    for (const auto& complexSelector : argument)
        scanHasArgument(complexSelector, info);
    return info.properties();
}

template<typename KeyType, typename Hash, typename HashTraits>
static Vector<InvalidationRuleSet>* ensureInvalidationRuleSets(const KeyType& key, HashMap<KeyType, std::unique_ptr<Vector<InvalidationRuleSet>>, Hash, HashTraits>& ruleSetMap, const HashMap<KeyType, std::unique_ptr<RuleFeatureVector>, Hash, HashTraits>& ruleFeatures)
{
    return ruleSetMap.ensure(key, [&] () -> std::unique_ptr<Vector<InvalidationRuleSet>> {
        auto* features = ruleFeatures.get(key);
        if (!features)
            return nullptr;

        struct RuleSetKey {
            MatchElement matchElement;
            IsNegation isNegation;
            const CSSSelectorList* invalidationSelector { nullptr };
            const CSSSelectorList* scopeSelector { nullptr };

            unsigned hash() const
            {
                Hasher hasher;
                add(hasher, matchElement.relation, matchElement.hasRelation, isNegation);
                if (invalidationSelector)
                    add(hasher, *invalidationSelector);
                if (scopeSelector)
                    add(hasher, *scopeSelector);
                return hasher.hash();
            }
            bool operator==(const RuleSetKey& other) const
            {
                return matchElement == other.matchElement
                    && isNegation == other.isNegation
                    && arePointingToEqualData(invalidationSelector, other.invalidationSelector)
                    && arePointingToEqualData(scopeSelector, other.scopeSelector);
            }
        };

        HashMap<GenericHashKey<RuleSetKey>, RefPtr<RuleSet>> ruleSetMap;

        for (auto& feature : *features) {
            auto key = GenericHashKey<RuleSetKey> { { feature.matchElement, feature.isNegation, &feature.invalidationSelector, &feature.scopeSelector } };

            auto& ruleSet = ruleSetMap.ensure(key, [] {
                return RuleSet::create();
            }).iterator->value;

            ruleSet->addRule(protect(*feature.styleRule), feature.selectorIndex, feature.selectorListIndex);
        }

        return makeUnique<Vector<InvalidationRuleSet>>(WTF::map(ruleSetMap, [](auto& entry) {
            auto& key = entry.key.key();
            entry.value->shrinkToFit();
            auto invalidationSelector = [&] {
                if (!key.invalidationSelector->isEmpty() && !key.scopeSelector->isEmpty())
                    return CSSSelectorParser::makeHasArgumentWithScope(key.invalidationSelector->first(), key.scopeSelector->first());
                if (!key.invalidationSelector->isEmpty())
                    return CSSSelectorList { *key.invalidationSelector };
                return CSSSelectorList { };
            }();
            // Null scopeSelector means scope-breaking; otherwise wrap a copy so it outlives this cache.
            RefPtr<const RefCountedCSSSelectorList> scopeSelector;
            if (!key.scopeSelector->isEmpty())
                scopeSelector = RefCountedCSSSelectorList::create(CSSSelectorList { *key.scopeSelector });
            return InvalidationRuleSet {
                WTF::move(entry.value),
                WTF::move(invalidationSelector),
                key.matchElement,
                key.isNegation,
                hasArgumentProperties(*key.invalidationSelector),
                WTF::move(scopeSelector)
            };
        }));
    }).iterator->value.get();
}

const Vector<InvalidationRuleSet>* ScopeRuleSets::idInvalidationRuleSets(const AtomString& id) const
{
    return ensureInvalidationRuleSets(id, m_idInvalidationRuleSets, m_features.idRules);
}

const Vector<InvalidationRuleSet>* ScopeRuleSets::classInvalidationRuleSets(const AtomString& className) const
{
    return ensureInvalidationRuleSets(className, m_classInvalidationRuleSets, m_features.classRules);
}

const Vector<InvalidationRuleSet>* ScopeRuleSets::attributeInvalidationRuleSets(const AtomString& attributeName) const
{
    return ensureInvalidationRuleSets(attributeName, m_attributeInvalidationRuleSets, m_features.attributeRules);
}

const Vector<InvalidationRuleSet>* ScopeRuleSets::pseudoClassInvalidationRuleSets(const PseudoClassInvalidationKey& pseudoClassKey) const
{
    return ensureInvalidationRuleSets(pseudoClassKey, m_pseudoClassInvalidationRuleSets, m_features.pseudoClassRules);
}

const Vector<InvalidationRuleSet>* ScopeRuleSets::hasPseudoClassInvalidationRuleSets(const PseudoClassInvalidationKey& key) const
{
    return ensureInvalidationRuleSets(key, m_hasPseudoClassInvalidationRuleSets, m_features.hasPseudoClassRules);
}

const HashSet<AtomString>& ScopeRuleSets::customPropertyNamesInStyleContainerQueries() const
{
    if (!m_customPropertyNamesInStyleContainerQueries) {
        HashSet<AtomString> propertyNames;

        auto collectPropertyNames = [&](auto* ruleSet) {
            if (!ruleSet)
                return;
            for (auto query : ruleSet->containerQueryRules()) {
                traverseFeatures(query->containerQuery().condition, [&](auto& containerFeature) {
                    CQ::collectCustomPropertyNames(containerFeature, propertyNames);
                });
            }
        };

        collectPropertyNames(&authorStyle());
        collectPropertyNames(userStyle());

        m_customPropertyNamesInStyleContainerQueries = propertyNames;
    }
    return *m_customPropertyNamesInStyleContainerQueries;
}

SelectorsForStyleAttribute ScopeRuleSets::selectorsForStyleAttribute() const
{
    auto compute = [&] {
        auto* ruleSets = attributeInvalidationRuleSets(HTMLNames::styleAttr->localName());
        if (!ruleSets)
            return SelectorsForStyleAttribute::None;
        for (auto& ruleSet : *ruleSets) {
            if (ruleSet.matchElement.relation != MatchElement::Relation::Subject)
                return SelectorsForStyleAttribute::NonSubjectPosition;
        }
        return SelectorsForStyleAttribute::SubjectPositionOnly;
    };

    if (!m_cachedSelectorsForStyleAttribute)
        m_cachedSelectorsForStyleAttribute = compute();

    return *m_cachedSelectorsForStyleAttribute;
}

bool ScopeRuleSets::hasMatchingUserOrAuthorStyle(NOESCAPE const WTF::Function<bool(RuleSet&)>& predicate)
{
    if (m_authorStyle && predicate(protect(*m_authorStyle)))
        return true;

    if (RefPtr userStyle = this->userStyle(); userStyle && predicate(*userStyle))
        return true;

    return false;
}

} // namespace Style
} // namespace WebCore
